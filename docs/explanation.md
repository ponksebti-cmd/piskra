# Piskra — how the language works

A detailed companion to [`docs/language.md`](language.md) (the short reference) and
[`README.md`](../README.md) (overview + benchmarks). It explains the compilation
pipeline, the language features, how the runtime handles each kind of value, the
complete set of built-in functions, every optimization that has been layered in,
and the day-to-day workflow for pulling changes, running the compiler, and opening
a pull request.

---

## 1. Big picture

Piskra is a small **dynamically typed** language that compiles straight to native
code. There is one language model and no modes:

- values keep their runtime types,
- variables may be rebound to values of any other type,
- collections may hold mixed values (functions in lists, nils in maps, nested containers),
- there is no interpreter and no static typing pass — every check that matters
  happens in the generated code or in the C runtime.

```
.pis source
   │  lexer + parser            (src/lexer.cpp, src/parser.cpp, src/ast.h)
   ▼
dynamic AST                    (ExprKind / StmtKind nodes, no type annotations required)
   │  code generator            (src/dynamic_codegen.cpp)
   ▼
QBE IL (.ssa)
   │  QBE backend               (pinned upstream commit + local patch)
   ▼
native assembly (x86-64 or ARM64)
   │  linked together with
   ▼
tagged-value C runtime          (runtime/piskra_dynamic.c/.h)  →  executable
```

Everything a program does at runtime — arithmetic, list growth, string building,
map lookup, function dispatch — is performed by the C runtime that is linked into
the same binary. The compiler's job is to emit QBE IL that calls into that runtime
efficiently, and to prove where it is allowed to skip the runtime entirely
(native integer slots, intrinsics, inline caches) without changing observable
behavior.

---

## 2. Language features

### 2.1 Values and variables

Seven runtime kinds: **numbers** (64-bit integers and doubles), **strings**,
**booleans**, **`nil`**, **lists**, **maps**, and **functions** (plus internal
reference and task values). Bindings are created by bare assignment — there is no
`let`/`var`:

```pis
value = 5
value = "five"      # rebinding to another type is normal
```

Top-level statements execute in order and are wrapped into a generated entry
point, or you can define `def main() { ... }` / `function main() ... end`
(but not both in one file). Comments are `--` or `#`.

### 2.2 Control flow

Lua-style blocks or brace blocks, both accepted:

```pis
if score >= 90 then
    print("high")
elseif score >= 50 then
    print("pass")
else
    print("fail")
end

while i < 10 {
    i += 1
}

for item in items do          # 1-based iteration over a list
    print(item)
end

for key, value in map do      # map entries in insertion order
    print(key, value)
end

for i = 1, 5 do               # numeric for, inclusive end
    print(i)
end
```

`break`, `continue`, `and`/`or`/`not` (also `&&`/`||`/`!`) are supported.

### 2.3 Functions

```pis
function greet(name)
    return "Hello, " .. name
end

double = x => x * 2
add = (x, y) => x + y

def short(a, b) {             # brace form of the same thing
    return a + b
end

function variadic(first, ...) # variadic tail
    return first
end
```

- Functions are first-class: they can be stored in lists, maps, and variables,
  returned from other functions, and passed to the built-in higher-order
  functions (`map`, `filter`, `reduce`, `any`, `all`).
- Closures capture their lexical environment by reference to the live scope.
- **Normal arguments are copied** (deep copy of nested lists and maps) at the
  call boundary; that is what makes `push(other, x)` inside a callee invisible to
  the caller. Extension methods declared with a leading dot
  (`function .rotate(self, n) ... end`) receive their receiver **by reference**
  instead, so they can mutate in place.
- The runtime implements this with per-function `copyArgs` and
  `referenceFlags` metadata (see §4.6).

### 2.4 Concurrency

```pis
task = spawn work(21)         # native worker thread
print(await task)
```

`spawn` and `parallel` start real pthreads and return task handles; `await` joins
and yields the result. Task arguments are copied like normal arguments. All
shared runtime operations are mutex-protected — but see the lock-elision
optimization in §6.4: while no thread has ever been created, every lock in the
process is a no-op.

### 2.5 Lists

- Literal: `[10, "Ali", nil]` — heterogeneous by design.
- **1-based indexing**: `xs[1]` is the first element; `insert(0, v)` inserts at
  the front; out-of-range reads return `nil` instead of erroring.
- `range(stop)`, `range(start, stop)`, `range(start, stop, step)` build lists
  (stop exclusive, negative steps allowed).
- Python-style comprehensions with filters, nested clauses, and pair unpacking:
  `[n * n for n in range(10) if n % 2 == 0]`; dictionary comprehensions
  `{k: v for ...}`.
- `.count` (field) and `len(xs)` (function) both give the size.

### 2.6 Maps

- Literal: `{name: "Ali", "city": "Algiers"}` — keys may be strings, numbers,
  or booleans, but not `nil`.
- **Insertion order** is preserved (linked entry list, not a hash table).
- Access by `m["key"]` or `m.key`; assignment through either form works.
- `globals()` returns a **live map view** of the global environment: writing to
  it defines globals, and it stays in sync with the program's own bindings.

### 2.7 Strings

- Immutable; indexing `s[i]` yields a one-character string (byte-oriented).
- Concatenation with `..` or `+`; interpolation with `{expr}` inside literals:
  `"Hello, {name}!"`.
- `str(value)` converts anything to its string form.

### 2.8 Operators

| Group | Operators |
| --- | --- |
| Arithmetic | `+ - * / %` (also compound `+= -= *= /= %=`) |
| Bitwise | `& \| ^ ~ << >>` |
| Comparison | `== != < <= > >=` |
| String concat | `..` and `+` |
| Logical | `and or not` (also `&& \|\| !`) |
| Membership | `for x in xs` (statement level; no binary `in` operator) |

Integer `/` and `%` use hardware division unless a constant divisor lets the
compiler substitute a magic multiply (see §6.1).

### 2.9 Structs

`struct` declares a nominal record shape with typed fields; struct literals
produce map-backed values, so structs are ordinary dynamic values underneath:

```pis
struct Point {
    x: Int,
    y: Int,
}

def add(p: Point, q: Point) -> Point {
    return Point { x: p.x + q.x, y: p.y + q.y }
}

r = Point { x: 3, y: 4 }
r.x = 5                    # fields read and written like map entries
```

Parameter and return annotations (`p: Point`, `-> Point`) are parsed but do
**not** create a static mode — they never change runtime typing or checking.

---

## 3. Built-in functions

Piskra has **48 built-in names** (47 distinct implementations — `print` and
`puts` share one). They follow one design rule that the language applies
everywhere:

> **Free functions, lowerCamalCase, polymorphic short names.**
> You call `sort(xs)`, not `xs.sort()`; multi-word names are camelCase
> (`indexOf`, `startsWith`, `toLower`); names that work across types stay short
> and type-agnostic (`len`, `type`, `str`, `indexOf`, `has`, `get`, `concat`).
> Read-only functions return **new** values; mutation is explicit in `push`,
> `pop`, and `delete`.

All builtins are ordinary first-class values: they can be rebound like any
variable (`len = mylen` re-routes subsequent calls), stored in lists, and passed
around. The compiler's intrinsic fast paths detect shadowing and fall back to
dynamic calls automatically (see §6.3).

### 3.1 Core

| Function | Signature | Behavior |
| --- | --- | --- |
| `range` | `range(stop)` / `range(start, stop)` / `range(start, stop, step)` | List of integers; stop exclusive; step may be negative; step 0 is an error. Builds packed integer storage directly. |
| `print` / `puts` | `print(v1, v2, ...)` | Tab-separated values plus newline; returns `nil`. |
| `len` | `len(v)` | Element count of list/map, byte length of string; `0` otherwise. |
| `str` | `str(v)` | String form of any value (`"list"`, `"map"`, number formatting, …). |
| `int` | `int(v)` | Truncate/parse toward an integer (strings parse numerically). |
| `float` | `float(v)` | Value as a double. |
| `type` | `type(v)` | One of `nil number boolean string list map function task`. Allocation-free (§6.5). |
| `push` | `push(list, v)` | Appends; the list argument is by-reference. Non-list first argument is a runtime error. |
| `pop` | `pop(list)` | Removes and returns the last element, or `nil` when empty. |
| `globals` | `globals()` | Live map view of the global scope. |

### 3.2 Lists

| Function | Behavior |
| --- | --- |
| `sort(list)` | **New** list, ascending. Numbers compare numerically, strings bytewise, mixed lists fall back to a deterministic kind order (nil < bool < number < string < list < map < function < task). No allocation beyond the result: in-place quicksort over a temporary pointer/int buffer. |
| `reverse(list)` | New list with reversed order. |
| `slice(list, from, to)` | New list, **1-based inclusive** on both ends; bounds are clamped; `slice(xs, 9, 20)` of a short list is `[]`. |
| `concat(a, b)` | Two lists → new list; two strings → joined string. |
| `indexOf(v, x)` | List: **1-based** index of first element equal to `x`, else `nil`. String: byte position of first occurrence of substring, else `nil`. |
| `has(v, x)` | Map: whether the **key exists** (even if its value is `nil`). List: membership test. |
| `join(list, sep?)` | Elements stringified and joined (`sep` defaults to `""`). |
| `map(list, f)` | New list of `f(item)` results. |
| `filter(list, f)` | New list of items where `f(item)` is truthy. |
| `reduce(list, f, init)` | Folds left: `f(acc, item)` starting from `init`. |
| `any(list, f)` / `all(list, f)` | Short-circuit existence/universal tests. |
| `sum(list)` | Numeric sum; integers accumulate exactly (wrapping like `+`), any float promotes the result to double; non-numbers count as `0`, mirroring `+` semantics. Empty list → `0`. |
| `min(...)` / `max(...)` | One list argument → extreme element (returns the element itself, not a copy-coerced number); two or more arguments → pairwise extreme. Empty → `nil`. |

### 3.3 Maps

| Function | Behavior |
| --- | --- |
| `keys(map)` | New list of keys in insertion order. Also accepts a list (returns `1..n`). |
| `values(map)` | New list of values in insertion order. |
| `delete(map, key)` | **Mutates**: removes the entry and returns the removed value, or `nil`. |
| `merge(a, b)` | New map; values from `b` overwrite values from `a` on key collision. |
| `get(c, key, default?)` | Map → value or default (`nil` if omitted); list → 1-based element or default; string → one-character string or default; unknown container → default. |

### 3.4 Strings

| Function | Behavior |
| --- | --- |
| `split(s, sep)` | List of parts. Empty `sep` splits into single characters. |
| `trim(s)` | Removes leading/trailing ASCII whitespace. |
| `replace(s, from, to)` | Replaces every occurrence; empty `from` returns a copy unchanged. |
| `startsWith(s, p)` / `endsWith(s, p)` | Boolean prefix/suffix test. |
| `toLower(s)` / `toUpper(s)` | ASCII case conversion (bytes untouched otherwise). |
| `repeat(s, n)` | `s` concatenated `n` times; `n <= 0` → `""`. |
| `substring(s, from, to)` | 1-based inclusive, clamped; empty range → `""`. |
| `ord(s, i?)` | Byte value of position `i` (default 1); out of range → `nil`. |
| `chr(n)` | One-character string for byte `0..255` (error outside). |

### 3.5 Math

| Function | Behavior |
| --- | --- |
| `abs(x)` | Integer absolute value (safe at `LLONG_MIN`), or `fabs` for floats. |
| `floor(x)` / `ceil(x)` / `round(x)` | Toward -∞ / +∞ / half-away-from-zero; integer inputs pass through untouched (exact, no double round-trip); values too large for `int64` stay doubles. |
| `sqrt(x)` | Square root as double (negative input → NaN). |
| `pow(a, b)` | `pow(a, b)` as double. (`^` in Piskra is bitwise XOR, so this is the exponentiation function.) |

### 3.6 Built-in methods

A small set of **method-style** helpers exists for mutation ergonomics — the
one deliberate exception to the free-function rule, because `xs.push(v)` reads
as a mutation of `xs`:

- lists: `.add(v)` / `.append(v)`, `.insert(index, v)`, `.remove(v)`,
  `.removeAt(index)`
- maps: `.remove(key)`
- `.count` field on lists and maps (also reachable as `len(x)`)

### 3.7 Higher-order example

```pis
xs = [5, 3, 1, 4, 2]
print(join(sort(xs), ","))                     # 1,2,3,4,5
print(sum(xs), min(xs), max(xs))               # 15 1 5
print(join(map(xs, v => v * v), ","))          # 25,9,1,16,4
print(join(filter(xs, v => v > 2), ","))       # 5,3,4
print(reduce(xs, (a, b) => a + b, 0))          # 15

m = {"b": 2, "a": 1}
print(join(keys(m), ","), get(m, "a", 0))      # b,a 1
print(delete(m, "b"), has(m, "b"))             # 2 false

print(toUpper("hi"), join(split("a,b,c", ","), "|"))   # HI a|b|c
print(abs(-2.5), round(2.5), pow(2, 10))               # 2.5 3 1024
```

---

## 4. How the runtime handles things

All of this lives in `runtime/piskra_dynamic.c` / `.h`.

### 4.1 Tagged values

Every runtime value is a `PValue`:

```c
struct PValue {
    VTag tag;                     // V_NIL V_INT V_FLOAT V_BOOL V_STRING
                                  // V_LIST V_MAP V_FUNCTION V_REF V_TASK
    union {
        long long integer;
        double real;
        int boolean;
        char *string;
        struct { PValue **items; long long *intItems; size_t len, cap;
                 int integerOnly; int width; unsigned rc; } list;
        struct { Entry *first, *last; size_t len;
                 PEnv *viewEnv; unsigned long long gen; } map;
        struct { PFunction call; PEnv *env; const char *referenceFlags;
                 long paramCount; int copyArgs; } function;
        struct { PValue **slot; } reference;
        PTask *task;
    } as;
};
```

Values are heap-allocated (with two notable exceptions in §6.4) and tracked in
an allocation registry so `p_shutdown` can reclaim them.

### 4.2 Numbers

- `V_INT` is a 64-bit signed integer; `V_FLOAT` is a C `double`.
- Mixed arithmetic promotes to double; comparisons between ints and floats go
  through `double` (`number()`), so `5 == 5.0` is true.
- `p_int(n)` returns a **shared singleton** from a small-integer cache for
  frequently used small values, avoiding an allocation per box.
- Integer `/` and `%` follow C truncation semantics with an explicit
  divide-by-zero runtime error.

### 4.3 Strings

- Immutable byte arrays (`char *`), NUL-terminated; `len`/indexing are byte-based.
- Built incrementally with `PStringBuilder` (doubling capacity) for `join`,
  `replace`, interpolation, and the `..`/`+` operators.
- Conversion of non-strings goes through `p_to_string`; the helper
  `discard_string_conversion` frees temporaries only when a conversion actually
  allocated, so passing an existing string through never copies.
- String **literals** are memoized by the compiler (§6.6): evaluating the same
  literal repeatedly returns the same immutable `PValue`.

### 4.4 Lists

Two representations, one semantics:

1. **Packed integer storage** (`integerOnly == 1`): elements live in a raw
   `long long *intItems` array with a byte `width` of **1, 2, 4, or 8** — the
   narrowest that has ever been needed. `push` of an out-of-range value widens
   the array in place transparently. Iteration reads with width-aware
   sign-extending loads (`loadsb`/`loadsh`/`loadsw`/`loadl`), so a million-element
   `int8` list uses ~1 MB and stays in cache.
2. **Boxed storage** (`integerOnly == 0`): a plain `PValue **items` array that
   can hold *anything* — strings, nested lists, functions, nil.

Promotion is automatic and one-way: pushing a non-integer (or a value outside
the current width) converts the list to the wider representation. Nothing about
the language changes — mixed lists were always legal; packed storage is just an
internal compression for the common case.

All indexing is **1-based** at the API boundary (`list_at(list, i)`), with the
0-based raw index used only inside the runtime.

### 4.5 Copy-on-write

Function arguments are deep-copied by default, but copying a 60K-element list on
every call would dominate real programs. Instead, for `integerOnly` lists:

- `clone_value` **shares** the storage and bumps a reference count (`rc`);
- every mutator (`push`, `pop`, `insert`, `remove`, `removeAt`, `remove`,
  in-place widening) **unshares first** if `rc > 1`, copying width-aware into
  fresh storage;
- boxed lists are memo-cloned (a clone map guards against cycles and repeated
  elements) because sharing them would alias nested containers;
- storage is **never freed while a stale reference might exist** — a
  too-high `rc` costs one redundant copy later, which is always safe; a
  too-low `rc` would be a use-after-free. `p_shutdown` reclaims everything.

The observable rule: mutating a copy never touches the original, and sharing is
invisible (tests: `list_cow_isolation`, `list_weird_contents`).

### 4.6 Functions and the call boundary

A `PValue` of kind `V_FUNCTION` carries:

- `call` — the C function pointer (builtin or generated `piskra_fn_N`),
- `env` — the captured environment,
- `referenceFlags` — per-parameter `"0"/"1"` string: `1` means by-reference
  (used by `push`, `pop`, extension-method receivers),
- `paramCount`, `copyArgs` — argument handling metadata.

`p_call` has a **direct fast path**: when no argument is a `V_REF` and no
`copyArgs` list/map argument needs cloning, it invokes the function in place
without allocating an argv array. Otherwise it walks the arguments, dereferences
references, and clones containers as declared.

Generated functions receive their environment as a linked chain of `PEnv`
scopes (`parent` pointer + entry list). Name lookup walks the chain; entries can
hold an *alias* slot (used for by-reference parameters) so writes through a
reference update the original binding.

### 4.7 Maps

- Insertion-ordered doubly-linked `Entry` list: `key` (string form),
  `keyValue` (original key value for equality), `value`, `next`.
- `nil` keys are rejected; `gen` (generation counter) invalidates inline caches
  after structural changes.
- Lookups use `equal()` — numeric cross-type equality, bytewise string equality,
  identity for containers.
- The `globals()` view wraps a `PEnv` (`viewEnv != NULL`) and routes reads and
  writes through the environment instead of the entry list.

### 4.8 Memory

- Every allocation goes through `p_alloc` into a hash-tracked registry.
- There is **no tracing GC yet**: dynamic values, environments, and closures are
  retained until process exit to sidestep reference cycles. List buffers and
  removed map entries *are* released when replaced/removed; long-running
  programs may accumulate unreachable values until shutdown reclaims the
  registry. This is a documented trade-off, not an accident.
- `p_free` on an unregistered pointer (e.g. a static singleton or a C string
  literal) is a no-op, which is what makes shared singletons safe.

### 4.9 Threads

`p_locks_active` starts at `0` and flips to `1` immediately before the first
`pthread_create`. While it is `0`, `P_LOCK`/`P_UNLOCK` compile to nothing — the
single-threaded program pays zero synchronization cost. The flag is never
cleared, so once threads exist all subsequent critical sections are genuinely
serialized.

---

## 5. Error handling

- Syntax errors fail at parse time with position information (`piskra check`
  runs only this stage).
- Runtime errors print `piskra: <message>` to stderr and exit non-zero:
  calling a non-function, `chr` out of range, `sort` of a non-list, division by
  zero, `nil` used as a map key, field assignment on a non-map, etc.
- Type mismatches in *operators* are permissive by design (`+` coerces via
  `integer()`/`number()`), matching the dynamic philosophy; functions that have
  a clear domain (`sort`, `delete`, `chr`) fail loudly instead of guessing.

---

## 6. Optimizations

Every optimization below follows one rule: **guard + fallback**. If a fast path
cannot prove it is safe at runtime, it deopts to the generic dynamic path, and
the language model never narrows (see §6.7).

### 6.1 QBE backend patch — constant division

`tools/qbe-const-div.patch` (applied by `tools/make_qbe.sh` to the pinned QBE
commit) strength-reduces constant `div`/`rem` in the amd64 instruction selector:
a magic multiply + shift instead of `idiv`. On top of that, the Piskra codegen
emits a **sign-guarded unsigned division path** (`emitGuardedConstDivMod`): if
the dividend is non-negative (checked with one `csgel`), the hot case skips the
absolute-value and sign fix-up entirely. Divide-by-zero stays on a checked path
so the usual runtime error still fires.

### 6.2 Native integer slots

Integer-only locals that can be proven unobservable (never captured by a
closure, never passed by reference, never rebound to another type) are stored in
raw `alloc8` slots and manipulated with plain QBE `add`/`sub`/`mul` — no
boxing, no runtime call. The analysis (`nativeIntVars_`) conservatively *erases*
a variable as soon as any statement could make the optimization observable.

### 6.3 Guarded integers and loop-invariant guard hoisting

A weaker tier: variables seeded with integers but possibly rebound (e.g.
`total += "!"` later) get a **runtime flag**. The generated code branches:
while the flag says "still native", read the raw slot; once deopted, read the
boxed value from the environment. Compound-assignment guards that are
loop-invariant are **hoisted out of the loop** (`emitHoistedGuards`), so a
million-iteration loop pays the check once, not per iteration.

### 6.4 Builtin intrinsics (S1/S2) with shadow guards

For programs where no binding site can shadow a builtin (`stableBuiltins_`),
the compiler emits direct runtime calls, skipping `env_get` + `p_call`:

| Builtin | Direct call |
| --- | --- |
| `push(xs, v)` with native int value | `p_list_push_int` (no boxing) |
| `push(xs, v)` otherwise | `p_list_add` |
| `len(x)` | `p_count` then `p_int` |
| `pop(xs)` | `p_list_pop` |
| `type(v)` | `p_type_of` / `p_type_of_int` (§6.6) |

Two independent guards keep this honest: the compile-time
`stableBuiltins_` set (the program contains no assignment to that name) and the
runtime `inlineIntShadowedNames_` check (in case a binding appears through a
path the static scan cannot see). The `builtin_shadow` test proves that
`push = custom` or `len = mylen` re-routes subsequent calls to the rebound
value.

`range(...)` builds its result with `p_list_push_int` directly, so a 10M-element
range never touches the boxed path.

### 6.5 Direct-call fast path & static environment keys

- `p_call` invokes the target in place when argument handling permits
  (§4.6), which removes an argv allocation from every simple call.
- Environment keys created at compile time are **static strings** looked up by
  pointer equality first (`e->key == key || strcmp(...)`), falling back to
  `strcmp` only when the pointers differ. Hot variable reads therefore compare
  two pointers instead of hashing or scanning characters.

### 6.6 Inline caches, literal memoization, `type()` singletons

- **Monomorphic inline cache** for constant-key reads: `m["v"]` and `obj.field`
  compile to `p_ic_index`/`p_ic_field`, which remember `(map, entry, gen)`.
  If the same map and generation come back, the cached entry pointer is used
  with zero searching; any structural change bumps `gen` and the cache
  self-invalidates. `count` is never cached because the runtime gives it
  special meaning.
- **String literals** are memoized (`p_literal_string`, a pointer-keyed cache
  over the static QBE data addresses): evaluating `"x"` inside a loop returns
  the same immutable `PValue` instead of malloc-ing a fresh one every
  iteration.
- **`type()`** compiles to a direct intrinsic returning **shared static
  singletons** — one permanent `PValue` per type name, `pthread_once`-initialized.
  No allocation, no `env_get`, no `p_call`. When the argument is a
  guaranteed-native integer, `p_type_of_int` skips boxing the integer too.
  Measured: a 1M-call `type(i) == "number"` loop dropped from **570 ms to
  146 ms**.

### 6.7 Packed lists, width-aware iteration, copy-on-write

Described in §4.4/§4.5; the performance-relevant points:

- **Width-aware fast-For**: the list iteration fast path dispatches on the
  element width (`w==1 → loadsb, 2 → loadsh, 4 → loadsw, 8 → loadl`,
  address = `items + (i << log2w)`) and phi-merges the loaded value — there is
  **no widen-before-iterate step**, so iterating a packed list keeps its small
  working set (measured sum-loop: 0.047 ms vs 0.36 ms for the old widen path).
- **COW sharing** only for `integerOnly` lists (boxed lists would alias nested
  containers), unshare-at-mutator, storage never freed while stale references
  are possible.
- **Memory proof**: `range(0, 10000000)` peaks at **65 MB** where the
  equivalent C program using `long long` arrays uses 77 MB; an `int8` list uses
  1 byte per element.

### 6.8 What must never break (the guard+fallback checklist)

Regression tests pin each of these:

| Guarantee | Test |
| --- | --- |
| Mixed lists (strings, functions, nil, nested maps) work everywhere | `list_weird_contents` |
| Mutating a copy never touches the original; nested containers deep-clone | `list_cow_isolation` |
| Packed storage widens/promotes transparently, values round-trip | `list_packed_widths` |
| Shadowing a builtin re-routes calls (`push = custom`, `len = mylen`) | `builtin_shadow` |
| A variable that changes type deopts from native/guarded int paths | `50_guarded_integer_deopt` |
| Concurrent mutation disables the iteration fast path safely | fast-For guards |

### 6.9 Where this lands in practice

Median of five `--runs 7` suite invocations (x86-64 sandbox; see README for the
full table): scalar recurrence and helper calls at **parity with C -O2**, string
appends within ~20%, integer lists ~1.9x slower than the minimal C equivalent,
one-key map reads ~1.6x — versus hundreds of times slower for CPython. The
caveat in the README stands: this is not a claim that Piskra is generally "close
to C"; allocation-heavy or un-specialized code can still be much slower.

---

## 7. Workflow: pull, build, run, test, PR

### 7.1 Get the latest changes

```sh
# clone once
git clone https://github.com/ponksebti-cmd/piskra.git
cd piskra

# later: bring your branch up to date with main (or with your feature branch)
git checkout main
git pull origin main
git checkout -            # return to your working branch
git merge main            # or: git pull origin main   (while on your branch)
```

On a feature branch (`arena/…`), plain `git pull origin <your-branch>` updates
it from its own remote counterpart; `git pull origin main` folds the latest
`main` into it. Resolve any conflicts, then rebuild.

### 7.2 Build and run the compiler

```sh
make                 # first run also downloads/builds the pinned QBE (network needed)
make test            # builds + runs the full suite (57/57 expected)

./piskra run examples/hello.pis        # compile + execute in one step
./piskra compile examples/grade.pis -o grade   # produce a native binary
./piskra check my.pis                  # parse/syntax check only
./piskra help

# inspect the generated QBE IL
./piskra compile my.pis -o my --ssa my.ssa --keep-ssa
```

QBE is located via `$QBE_BIN`, `.qbe-build/qbe/qbe`, or `PATH`; `make qbe`
builds just the backend. Targets: x86-64 and ARM64 (Apple silicon handled).

### 7.3 Run the benchmarks

```sh
python3 benchmarks/performance/run.py --runs 7
```

Compiles first, verifies all three languages print identical output, then
reports median wall time per workload (Piskra / C -O2 / CPython).

### 7.4 Create a pull request

Commit your work on your branch and push it (GitHub credentials are already
configured in this environment — never paste tokens into chat):

```sh
git add -A
git commit -m "Describe the change"
git push origin arena/40830745-piskra
```

The push output prints a ready-made URL:

```
remote: https://github.com/ponksebti-cmd/piskra/pull/new/arena/40830745-piskra
```

Open that URL in a browser, **or** create the PR from the terminal with the
GitHub CLI:

```sh
gh pr create \
  --base main \
  --head arena/40830745-piskra \
  --title "Short summary of the change" \
  --body "What changed, why, and how it was tested (make test: 57/57; bench: ...)."
```

Check the PR afterwards with `gh pr checks <number>` or `gh pr view <number>`.
To merge once approved: `gh pr merge <number> --merge` (or `--squash` /
`--rebase`).

---

## 8. Repository map

| Path | Contents |
| --- | --- |
| `src/lexer.cpp`, `src/parser.cpp`, `src/ast.h` | Tokenizer, recursive-descent parser, AST node definitions |
| `src/dynamic_codegen.cpp` | The core: AST → QBE IL, all codegen optimizations (§6.2–§6.6) |
| `src/main.cpp` | CLI (`run`/`compile`/`check`/`help`), QBE invocation, native link line |
| `runtime/piskra_dynamic.c/.h` | Tagged-value runtime: values, lists, maps, envs, builtins, locks, registry |
| `tools/make_qbe.sh`, `tools/qbe-const-div.patch` | Pinned QBE build + const-division patch |
| `tests/run_tests.sh`, `tests/cases/*.pis` | Test suite: each case has `.pis` + `.stdout` (or `.error`) |
| `benchmarks/performance/` | Piskra/C/Python workload suite + `run.py` |
| `examples/` | Small sample programs (`hello`, `fizzbuzz`, `fibonacci`, `grade`, `structs_vec`) |
| `docs/language.md` | Short language reference |
| `docs/explanation.md` | This file |
