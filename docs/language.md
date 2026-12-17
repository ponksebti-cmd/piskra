# Piskra language reference

Piskra has one language model: dynamically typed runtime values. Comments start with `--`; `#` is also accepted.

New to the language? Start with the [documentation index](README.md), [fundamentals](fundamentals.md), [functions and arrow syntax](functions.md), or the [strings guide](strings.md). The runnable [`examples/language_tour.pis`](../examples/language_tour.pis) and [`examples/strings.pis`](../examples/strings.pis) demonstrate these features.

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

The numeric `for i = 1, 5` loop includes `5`; `range(1, 5)` excludes `5` and returns `[1, 2, 3, 4]`. `break` and `continue` control loops. Logical operators include `and`, `or`, `not` and `&&`, `||`, `!` spellings.

### Errors and exceptions

Runtime failures (division by zero, out-of-range writes, type errors, bad calls, `throw(...)`, `error(...)`) raise an error value: a map with `type` and `message` fields. `ErrorType` names the built-in categories (`Math`, `Type`, `Index`, `Memory`, `IO`, `User`). `warn(...)` writes a warning line to stderr and does not raise.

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

Out-of-range reads on ordinary lists and strings return `nil`; an out-of-range string write or a list write outside its allowed range raises an `Index` error. A list write at `len + 1` appends.

`finally` runs on every exit from the `try`/`catch` block: normal completion, an escaping error, or a `return`, `break`, or `continue` that leaves the block. An explicit `return`/`break`/`continue` inside `finally` overrides the pending one. Errors that no `try` catches end the program with a `piskra: Type: message` line on stderr and a non-zero exit status. Compiling a function that contains `try` disables unboxed-slot and fast-loop optimizations in that function so bindings remain visible to the handler arms.

## Functions and concurrency

See [Functions and arrow syntax](functions.md) for a beginner-friendly guide to anonymous functions, implicit and explicit return, closures, callbacks, defaults, and variadic functions.

```pis
function greet(name) {
    return "Hello, " .. name
}

double = x => x * 2
add = (x, y) => x + y
triple = function(n) { return n * 3 }
print((function(n) { return n * 2 })(21)) -- 42
print(join(map([1, 2, 3], n => n * 2), ", ")) -- 2, 4, 6
```

Functions are first-class, closures capture mutable lexical environments, and variadic functions accept `...`. `function(n) { ... }` is anonymous; `n => n * 2` is its compact arrow spelling. Arrow expression bodies return implicitly; brace-bodied arrows need explicit `return` to return a value. Use `() => value` for zero parameters and `(a, b) => value` for multiple parameters. Parameters can have defaults (`function f(a = 3, b = a + 2) { ... }`); defaults are evaluated only when omitted, in declaration order, and can reference earlier parameters. Required parameters cannot follow defaults. Lists, maps, and strings are shared objects: function arguments and assignments share the same value, so a callee that pushes to a list mutates the caller's list. Use `copy(value)` (or `value.copy()`) for a deep copy. Extension methods declared with a leading dot, such as `function .addSymbol(self, symbol) { ... }`, receive their receiver by reference. Functions may be declared with `function` or the compatible `def name(...) { ... }` form. Type annotations do not create a static mode; they are checked at runtime as described above. Function expressions with statement bodies also require braces.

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
function sep() { return "/" }    -- untagged = default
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

### Built-in `time` module

The runtime ships a `time` module, so no file is needed:

```pis
import time from "time"

-- wall-clock seconds since the Unix epoch (float, timezone-independent)
t = time.now()

-- monotonic clock: only ever increases, ideal for measuring durations
start = time.monotonic()
time.sleep(0.1)            -- suspend the current fiber for ~0.1s
elapsed = time.monotonic() - start

-- break an epoch (default: now) into parts; utc() is UTC, local() is local time
parts = time.local()
print(parts.year, parts.month, parts.day, parts.hour, parts.minute, parts.second)
-- parts.wday is the weekday (0 = Sunday); parts.yday is the day of the year

-- format an epoch with strftime directives ("%Y-%m-%d %H:%M:%S")
stamp = time.format("%Y-%m-%d %H:%M:%S", t)

-- the local date/time as "YYYY-MM-DD HH:MM:SS"
iso = time.dateString(t)

-- parse a "YYYY-MM-DD[ HH:MM:SS]" string back into an epoch float
epoch = time.parse("2024-06-15 12:30:45")
```

The module exports:

- `time.now()` → float epoch seconds from the system wall clock (UTC-based, so the number is identical in every timezone).
- `time.monotonic()` → float seconds from a monotonically increasing clock (not adjustable, unaffected by NTP steps); use it for elapsed-time measurements.
- `time.sleep(seconds)` → `nil`; suspends the calling fiber without blocking other fibers (cooperative scheduler).
- `time.utc([epoch])` / `time.local([epoch])` → a map with `year`, `month`, `day`, `hour`, `minute`, `second`, `wday` (0 = Sunday … 6 = Saturday), and `yday` (day of year). `epoch` defaults to `time.now()`.
- `time.format(fmt, [epoch])` → `strftime`-formatted string. `epoch` defaults to `time.now()`.
- `time.dateString([epoch])` → the local date/time as `"YYYY-MM-DD HH:MM:SS"`. `epoch` defaults to `time.now()`.
- `time.parse(str)` → float epoch seconds, parsing `"YYYY-MM-DD"` or `"YYYY-MM-DD HH:MM:SS"`. Seconds and beyond are optional; missing fields default to the start of that unit (midnight if the time is omitted).

All functions are calendar-correct (including leap years and leap days such as `2024-02-29`). On Windows the module falls back to the Win32 high-resolution clock and `gmtime_s`/`localtime_s`/`strftime`.

## Lists and maps

- `[10, "Ali", nil]` creates a heterogeneous list. List indexes start at `1`; `items.insert(0, value)` inserts at the front.
- Python-style comprehensions support nested clauses, filters, and pair unpacking: `[n * n for n in range(10) if n % 2 == 0]`.
- Dictionary comprehensions use `{key_expr: value_expr for ...}`.
- `range(stop)`, `range(start, stop)`, and `range(start, stop, step)` produce lists; stop is exclusive and step can be negative.
- Maps accept string, numeric, and boolean keys (not `nil`), preserve insertion order, and support both `item["name"]` and `item.name` access. Lookups are hash-backed (insertion order is still the iteration order), and any hashable value — including lists and maps — can be a key, matched structurally.
- `for value in items` iterates list values; `for key, value in map` iterates map entries.
- Lists expose mutation methods including `items.insert(index, value)`, `items.remove(value)`, `items.removeAt(index)`, and the free `pop(items)` function; `.count` returns size.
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

## HTTP requests: the `requests` module

`import requests from "requests"` provides synchronous HTTP/HTTPS requests.
Plaintext `http://` requests are served by a small, dependency-free HTTP/1.1
engine built into the runtime (`runtime/http_lib.*`, raw POSIX sockets:
manual request/response framing, chunked-transfer decoding, keep-alive
connection pooling, redirects, timeouts, and streaming), while `https://`
requests use the host libcurl runtime for TLS. The module buffers responses
for straightforward text/JSON workflows and caps them at 16 MiB by default.

- Convenience methods: `get`, `post`, `put`, `patch`, `delete`, `head`, and
  `options`. Each takes a URL and optional options map. `request(method,
  url[, options])` supports custom HTTP methods.
- Request options: `headers`, `params` (map or list of key/value pairs),
  `body`, `json`, `form`, `timeout` (default 30 seconds), `connectTimeout`
  (default 10 seconds), `maxBytes` and `maxRequestBytes` (each default
  16 MiB, maximum 1 GiB),
  `followRedirects` (default true), `maxRedirects` (default 5), `verifyTLS`
  (default true), `userAgent`, `proxy`, `auth: {username, password}`,
  `bearer`, `cookies`, and `baseURL` for sessions. `json` encodes Piskra
  data as JSON and selects the JSON content type unless overridden;
  `form` URL-encodes a map.
- The response map has `status`, `ok`, `url`, `redirected`, `redirectCount`,
  `elapsed`, `bytesReceived`, `contentType`, `headers` (lowercase names),
  `headerValues` (lists for repeated headers), `cookies`, and `body`. Methods
  `text()`, `bytes()`, `json()`, `header(name[, default])`, and
  `raiseForStatus()` provide common access patterns. HTTP error statuses are
  returned normally; call `raiseForStatus()` to turn a 4xx/5xx response into
  a catchable error.
- `session([defaults])` creates a reusable client with connection reuse,
  cookies, and default options such as `baseURL`, headers, timeout, and
  proxy. It exposes the same HTTP methods, `request(...)`, `close()`, and
  `isClosed()`.

TLS verification is on by default. Only HTTP and HTTPS URLs are accepted;
URLs with embedded credentials, invalid header names, and header line breaks
are rejected. Redirects are followed manually with a finite limit, and
`Authorization` and explicit `Cookie` headers are not forwarded to a
redirected origin. Response headers are limited to 64 KiB. Timeouts and body
limits apply to each transfer, including redirects.

```pis
response = requests.post("https://api.example.test/items", {
    json: {name: "Ada"},
    timeout: 8,
    headers: {"authorization": "Bearer token"}
})
if response.ok {
    print(response.json())
}
```

### Low-level HTTP

The same dependency-free engine is also exposed directly for code that wants
manual control over sockets, framing, and connection reuse.

- `requests.raw(method, url[, options])` sends a single request with the
  built-in engine (plaintext `http://` only; `https://` is forwarded to the
  libcurl-backed `request`, since the engine has no TLS). It returns the same
  response map as the high-level methods.
- `requests.connect(host, port[, options])` opens a persistent, manually
  controlled connection and returns a `Connection` object with the verbs
  `request(method, target[, options])`, `get`, `post`, `put`, `patch`,
  `delete`, `head`, `options`, plus `close()` and `isOpen()`. When `target`
  is a path (e.g. `"/index.html"`) it is sent on the open socket; a full
  `http://` target switches the request host/path. The connection is reused
  across calls while keep-alive holds and is not returned to the shared pool.
- `requests.poolStats()` returns a map with `total` (idle, reusable
  connections), `live` (open connections handed out), and `perHost` (a map of
  `"host:port"` to idle counts). `requests.poolDrain()` closes all idle
  pooled connections.

```pis
conn = requests.connect("api.example.test", 80)
page = conn.get("/v1/status")
if page.ok { print(page.text()) }
conn.close()

s = requests.poolStats()
print(s.total)   -- idle pooled connections
```

## JSON: the `json` module

`import json from "json"` provides fast JSON parsing and encoding. Its
native core is the vendored, MIT-licensed [yyjson](https://github.com/ibireme/yyjson)
parser/writer; it is compiled and linked only when a program imports `json`.
JSON objects become maps with string keys, arrays become lists, JSON `null`
becomes `nil`, and booleans and strings retain their types. Signed/unsigned
integers fitting Piskra's integer range remain integers; larger integer
values become floating point. Duplicate object keys use the last value.

- `parse(text[, options])` converts JSON text to Piskra values. Parsing is
  strict by default; an options map may set `allowComments: true`,
  `allowTrailingCommas: true`, or `allowInfAndNan: true` (the latter is a
  non-standard extension). Errors are catchable and include the byte offset.
  Invalid UTF-8, malformed escapes, unpaired UTF-16 surrogates, and trailing
  non-whitespace content are rejected.
- `stringify(value[, options])` encodes supported values. A boolean `true`
  enables two-space indentation, or pass an options map with `pretty`,
  `escapeUnicode`, and/or `newline` set to `true`. Cycles, non-string map
  keys, unsupported values, and structures deeper than 512 levels produce
  catchable errors. Non-finite numbers encode as JSON `null`.
- `validate(text)` returns a boolean for strict JSON validity without
  constructing Piskra maps/lists.
- `minify(text[, options])` parses and emits compact JSON; optional parse
  options are the same as for `parse`.
- `pretty(text)` parses and re-encodes JSON with two-space indentation.
- `typeOf(value)` returns `"object"`, `"array"`, `"string"`, `"number"`,
  `"boolean"`, or `"null"`; `isObject(value)` and `isArray(value)` are
  convenience predicates.

The module handles text independently of files, so it composes with `fs`
while also working for strings from network or other sources:

```pis
config = json.parse(fs.readFile("settings.json"))
text = json.stringify(config, {pretty: true, newline: true})
```

## Files: the `fs` module

The built-in `fs` module is the beginner-friendly, path-based way to work
with files and directories. Import it with `import fs from "fs"`. Unlike
`raw.fs`, it hides file handles, creates parent directories for file writes,
and uses catchable errors that include the operation and path.

- Text files: `readFile(path)`, `writeFile(path, text)`,
  `appendFile(path, text)`, `readLines(path)`, and
  `writeLines(path, lines)`. `writeLines` writes one line per list item
  (including a final newline for a non-empty list).
- JSON: `readJson(path)` parses JSON objects as maps and arrays as lists;
  `writeJson(path, value[, pretty])` serializes supported Piskra values.
  The optional third argument enables indented output. Cyclic or unsupported
  values are rejected rather than silently omitted.
- Queries: `exists(path)`, `isDir(path)`, `isFile(path)`, `stat(path)`
  (map with `exists`, `isDir`, `isFile`, `size`, and `mtime`), `size(path)`,
  and `list(path)` (entry names).
- Directories and files: `cwd()`, `chdir(path)`, `home()`, recursive,
  idempotent `mkdir(path)`, `removeFile(path)`, `removeDir(path)` for an
  empty directory, and recursive `removeAll(path)`. `move(src, dst)`,
  `rename(src, dst)`, and `copy(src, dst)` operate on paths.
- Temporary paths: `tempDir()` creates a temporary directory and
  `tempFile()` creates a temporary file.
- Path helpers: `join(...)`, `basename(path)`, `dirname(path)`, `ext(path)`,
  `norm(path)`, and `abs(path)`. `SEEK_SET`, `SEEK_CUR`, and `SEEK_END`
  are constants used by open file objects.
- `open(path[, mode])` returns a File object exposing `read([count])`,
  `readAll()`, `readLine()`, `write(text)`, `seek(offset[, origin])`,
  `tell()`, `eof()`, `flush()`, and `close()`. Its `path` and `closed`
  fields are inspectable; stringifying it shows its path and closed state.
  Modes use standard C file mode strings such as `"r"`, `"w"`, `"a"`,
  and `"r+"`/`"w+"`.

## Low-level access: the `raw` module

The built-in `raw` module (imported with `import raw from "raw"`; a local
file named `raw` shadows it as usual) is implemented in C++ in the runtime
and linked into a program only when imported. It is *not* meant to be
beginner-friendly: it exposes the machine roughly as C does, with safety
where it is free (validated handles and ranges raise catchable errors
instead of corrupting memory) and explicit escape hatches where it is not.
It has six namespaces: `memory`, `os`, `fs`, `sync`, `net`, and `ffi`.

### `raw.memory`

Handle-based memory blocks. `alloc(n)` returns an opaque integer handle to
a zero-filled block; every operation validates the handle and the byte
range first, so out-of-bounds accesses, use-after-free, and double-free are
catchable errors. Handles are never reused within a process. Typed
accesses use `memcpy`, so unaligned offsets are safe.

- Lifecycle: `alloc(n)`, `free(h)`, `realloc(h, n)`, `size(h)`, `kind(h)`
  (`"heap"`, `"aligned"`, `"mmap"`, or `"filemap"`), `addr(h)` and
  `addrOf(h, off)` (raw addresses, for FFI interop).
- Alternate allocation: `alignedAlloc(n, align)`, `mapAnon(n)` (anonymous
  mmap), `mapFile(path)` (shared file mapping), `protect(h, flags)` with
  `PROT_READ`/`PROT_WRITE`/`PROT_EXEC` bit flags, and `pageSize()`.
- Typed accessors (host byte order): `readU8 readI8 readU16 readI16 readU32
  readI32 readU64 readI64 readF32 readF64(h, off)` and matching
  `write*(h, off, value)` (integer writes range-check; `readU64` wraps to
  the signed bit pattern so it round-trips).
- Explicit-endian variants of the 16/32/64-bit accessors:
  `readU32LE`, `readU32BE`, `writeF64BE`, and so on.
- Unchecked raw-address access (the escape hatch, null-checked only):
  `peekU8(addr)` … `peekF64(addr)` and `poke*(addr, value)`.
- Bulk/string helpers: `copy(dst, dstOff, src, srcOff, len)` (overlap-safe),
  `set(h, off, byte, len)`, `readStr`/`writeStr` (NUL-terminated),
  `allocStr(s)` (a block holding a copy of a string plus its NUL).
- Struct packing: `pack(fmt, ...)` returns a block, `unpack(fmt, h[, off])`
  returns a list, `fmtSize(fmt)` returns the byte size. The format is an
  optional prefix (`<` little-endian, `>` big-endian, `=` host order
  packed, `@` host order with C alignment padding — the default) followed
  by `[count]type` items: `b B h H i I l L q Q f d` scalars (`l`/`L` follow
  C `long`), `P` pointer-sized unsigned, `c` one byte, `s` a counted byte
  string, `x` a pad byte.
- Bytes utilities: `randomBytes(n)` (OS randomness as a binary string),
  `hex(h, off, len)`, `fromHex(s)`, `base64(h, off, len)`, `fromBase64(s)`
  (the `from*` forms return blocks).

### `raw.os`

Environment, command line, clocks, processes, and the terminal.

- `getenv(name)` (string or `nil`), `setenv(name, value)`, `unsetenv(name)`,
  `environ()` (a map of all variables).
- `args()` — the program's command line as a list (`args()[1]` is the
  program path). With `piskra run file.pis -- a b`, everything after `--`
  is passed to the program.
- Identity: `pid()`, `ppid()`, `hostname()`, `cpuCount()`, `osName()`,
  `archName()`.
- Time: `timeWall()` (epoch seconds, fractional), `timeMono()` (monotonic
  seconds), `strftime(fmt[, epoch])`, `localtime(epoch)` / `gmtime(epoch)`
  returning `{year, month, day, hour, minute, second, wday, yday}` maps.
- Processes: `launch(argv)` returns a pid (stdio inherited);
  `waitPid(pid)` returns `{code, signal}` (`code` is -1 when signaled);
  `run(argv)` captures stdout and returns `{out, code, signal}`;
  `system(cmd)` returns `{code, signal}`; `kill(pid, sig)` returns a bool.
  Signal constants `SIGINT`, `SIGKILL`, `SIGTERM`, … and fds `STDIN`,
  `STDOUT`, `STDERR` are exported as integers.
- Terminal: `isatty(fd)`, `winsize()` (`{cols, rows}`), `setRaw(fd)` /
  `restore(fd)` (canonical mode + echo off), and `getch()` (one byte from
  stdin without waiting for a line; reads a single byte in raw mode).

### `raw.fs`

Files, directories, and lexical paths. File handles are validated integers.

- `open(path, mode)` with C modes (`"r"`, `"w"`, `"a"`, `"rb"`, …);
  `read(h, n)`, `readAll(h)`, `readLine(h)` (strips the newline),
  `write(h, s)`, `seek(h, off, whence)` with `SEEK_SET`/`SEEK_CUR`/`SEEK_END`,
  `tell(h)`, `flush(h)`, `eof(h)`, `fileno(h)`, `close(h)`.
- Whole-file helpers: `readFile(path)`, `writeFile(path, data)`,
  `appendFile(path, data)`. All raise catchable errors on failure.
- Directories: `cwd()`, `chdir(path)`, `list(path)` (sorted names),
  `mkdir(path[, recursive])`, `rmdir(path)`, `remove(path)` (file or empty
  dir), `rename(from, to)`, `tempDir()`, `tempFile()` (created paths).
- Queries: `exists(path)`, `isDir(path)`, `isFile(path)`,
  `stat(path)` → `{size, mtime, isDir, isFile}`.
- Paths (lexical, Python-like): `join(...)` (an absolute component resets
  the result), `basename(p)`, `dirname(p)`, `ext(p)` (includes the dot),
  `norm(p)`, `abs(p)`.

### `raw.sync`

Mutexes, condition variables, semaphores, read/write locks, and atomics on
`raw.memory` blocks. These block the OS thread: use them from `thread
function`s (in async fibers they stall the event loop's thread).

- `mutex()` / `rmutex()` (recursive), `lock(h)`, `unlock(h)`, `tryLock(h)`.
- `condvar()`, `condWait(cv, mutex)`, `condWaitTimeout(cv, mutex, seconds)`
  (true if signaled), `condSignal(cv)`, `condBroadcast(cv)`. The mutex must
  come from `mutex()` (a predicate should guard the wait, and signalers
  should set it under the lock).
- `semaphore(n)`, `semWait(h)`, `semTryWait(h)`, `semPost(h)`.
- `rwlock()`, `readLock`/`readUnlock`, `writeLock`/`writeUnlock`,
  `tryReadLock`, `tryWriteLock`. `destroy(h)` frees any sync object;
  `threadId()` returns a per-OS-thread integer.
- Atomics (64-bit, 8-byte aligned offsets in memory blocks):
  `atomicLoad(h, off)`, `atomicStore(h, off, v)`, `atomicAdd`/`atomicSub`
  (return the new value), `atomicExchange(h, off, v)` (returns the old),
  `atomicCas(h, off, expected, desired)` (returns whether it swapped).

### `raw.net`

TCP/UDP sockets (IPv4) and `poll`. Socket handles are validated integers;
failures raise catchable errors. Blocking calls block the OS thread —
from async code, use non-blocking sockets with `poll` or a thread.

- Servers/clients: `tcpServer(port)` (port 0 chooses a free port),
  `localPort(h)`, `localAddr(h)` (`{host, port}`), `accept(server)`,
  `tcpClient(host, port)`.
- Streams: `send(h, s)` (one send), `sendAll(h, s)`, `recv(h, n)` (up to n
  bytes; `""` at EOF), `recvAll(h, n)` (exactly n unless EOF), `close(h)`.
- Datagrams: `udp()`, `bindUdp(h, port)`, `sendTo(h, s, host, port)`,
  `recvFrom(h, n)` → `{data, host, port}`.
- Tuning: `setNonBlocking(h, bool)`, `setTimeout(h, seconds)` (a recv past
  the timeout raises), `resolve(host)` (list of IPv4 strings).
- `poll(readList, writeList, timeoutSeconds)` → `{read: [...], write: [...]}`
  with the ready handles in input order; timeout 0 is immediate.

### `raw.ffi`

Call C functions and pass Piskra functions as C callbacks, via libffi
(loaded with `dlopen` at first use; if libffi is unavailable, calls raise
a catchable error).

- `load()` → the main program (handle 0); `load(path)` → a library handle;
  `sym(lib, name)` → a function address; `close(lib)`.
- `func(lib, name, signature)` → a callable Piskra function;
  `call(address, signature, args...)` calls by address.
- Signatures look like `"i32(i32)"`, `"L(p)"`, `"i(p, ...)"`. Types:
  `void bool i8 u8 i16 u16 i32 u32 i64 u64 f32 f64 ptr str` and the
  one-letter forms `v b c C h H i I l L q Q f d p s` (`l`/`L` follow C
  `long`). `ptr` accepts an integer address, a string (temporary copy), or
  `nil`; `str` accepts a string (temporary NUL-terminated copy), an integer
  address, or `nil`. Temporary copies live until the call returns — a C
  function that retains pointers needs `memory.allocStr` instead. Variadic
  signatures (`...`) type extra arguments by value (int→i64, float→f64,
  string→str, bool→i32, nil→ptr). Structs are passed by pointer to memory
  blocks (use `pack`/`unpack` layouts); by-value struct returns are not
  supported.
- `callback(signature, fn)` → an address usable wherever a C function
  pointer is expected; `releaseCallback(addr)` frees it. Exceptions inside
  a callback do not unwind through C frames: they are recorded and
  re-raised after the FFI call returns; a wrongly-typed return becomes 0
  together with a pending error.
- `errno()` returns the errno captured after the last FFI call;
  `strerror(code)` renders an error code as text.

## Strings, operators, and built-ins

Strings support interpolation (`"Hello, {name}!"`), concatenation via `..` or `+`, and `str(value)`. The [Strings guide](strings.md) documents `split`, `join`, `trim`, `replace`, `startsWith`, `endsWith`, `toLower`, `toUpper`, `repeat`, `substring`, `indexOf`, `ord`, and `chr` with examples and edge cases. String indexes and positions are 1-based and byte-oriented; `substring(text, from, to)` includes `to`, `indexOf` returns `nil` if not found, and `slice` is for lists, not strings. `len`, `int`, `float`, `type`, `globals`, `print`, and `puts` are ordinary runtime functions and can be rebound. `type(value)` returns a runtime type name; `globals()` is a live map view. `wait(seconds)` sleeps for the given number of seconds (default 1, fractions allowed), `input(prompt)` reads a line from stdin (the prompt is optional; at EOF it returns an empty string), `clear()` clears the terminal, and `exit(code)` terminates the process immediately with the given status (default 0). Calling a non-function is a runtime error.

Arithmetic and comparison operators include `+ - * / %`, `== != < <= > >=`, membership `in`, bitwise `& | ^ ~`, and shifts `<< >>`. Compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`) are supported. Equality is structural for lists and maps: `[1, 2] == [1, 2]` and `{a: 1, b: 2} == {b: 2, a: 1}` are both `true` (map order does not matter, numeric `1` equals `1.0`), and cyclic structures compare coinductively.

## Compilation and optimization

`.pis → lexer/parser → dynamic AST → QBE IL → native assembly + tagged-value runtime`

Programs are compiled to native x86-64 or ARM64 code via QBE on Linux/macOS; Windows x64 is experimental and Windows ARM64 is unsupported; there is no bytecode interpreter and no static-language compiler path. Proven integer-only locals and numeric loops can use native integer slots. For eligible side-effect-free integer worker functions, the compiler emits a guarded native specialization and dispatches to it only when the arguments are integers; all other calls use the ordinary dynamic implementation. This keeps the syntax and dynamic behavior unchanged while specializing predictable work. Dynamic values are reference-counted. Values a program creates are reclaimed as scopes and function calls unwind, and a cyclic garbage collector periodically frees unreachable cycles (for example a list that contains itself). The collector does not run while native tasks are active or shared runtime locks are held. Memory statistics are available through `memoryStats()` and extension code may call `p_memory_stats`.

`piskra check file.pis` parses and semantically checks the entry file and imported modules without generating code. Runtime name resolution and type behavior remain dynamic.
