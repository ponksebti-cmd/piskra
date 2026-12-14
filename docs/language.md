# Piskra language reference

Piskra has one language model: dynamically typed runtime values. Comments start with `--`; `#` is also accepted.

## Values and variables

Values include numbers, strings, booleans, `nil`, lists, maps, and functions. Bindings are created by assignment and may be rebound to any value:

```pis
value = 5
value = "five"
```

There are no `let` or `var` declaration keywords. Top-level statements execute in order and are wrapped in a generated entry point. You may instead define `def main() { ... }` or `function main() { ... }`; do not combine an explicit `main` with top-level executable statements.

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

## Functions and concurrency

```pis
function greet(name) {
    return "Hello, " .. name
}

double = x => x * 2
add = (x, y) => x + y
```

Functions are first-class, closures capture mutable lexical environments, and variadic functions accept `...`. Normal function arguments are copied (including nested lists and maps). Extension methods declared with a leading dot, such as `function .addSymbol(self, symbol) { ... }`, receive their receiver by reference. Functions may be declared with `function` or the compatible `def name(...) { ... }` form. Type annotations, where present in existing brace-form programs, do not create a static mode or change runtime typing. Function expressions with statement bodies also require braces.

`spawn` and `parallel` start native worker threads and return task handles; `await` waits and returns a result. Task arguments are copied, output and shared runtime operations are synchronized, and unawaited tasks are joined during shutdown.

```pis
function work(n) {
    return n * 2
}
task = spawn work(21)
print(await task)
```

## Lists and maps

- `[10, "Ali", nil]` creates a heterogeneous list. List indexes start at `1`; `insert(0, value)` inserts at the front.
- Python-style comprehensions support nested clauses, filters, and pair unpacking: `[n * n for n in range(10) if n % 2 == 0]`.
- Dictionary comprehensions use `{key_expr: value_expr for ...}`.
- `range(stop)`, `range(start, stop)`, and `range(start, stop, step)` produce lists; stop is exclusive and step can be negative.
- Maps accept string, numeric, and boolean keys (not `nil`), preserve insertion order, and support both `item["name"]` and `item.name` access.
- `for value in items` iterates list values; `for key, value in map` iterates map entries.
- Lists and maps expose mutation helpers including `insert`, `remove`, `removeAt`, and `pop`; `.count` returns size.

## Strings, operators, and built-ins

Strings support interpolation (`"Hello, {name}!"`), concatenation via `..` or `+`, and `str(value)`. `len`, `int`, `float`, `type`, `globals`, `print`, and `puts` are ordinary runtime functions and can be rebound. `type(value)` returns a runtime type name; `globals()` is a live map view. Calling a non-function is a runtime error.

Arithmetic and comparison operators include `+ - * / %`, `== != < <= > >=`, bitwise `& | ^ ~`, and shifts `<< >>`. Compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`) are supported.

## Compilation and optimization

`.pis → lexer/parser → dynamic AST → QBE IL → native assembly + tagged-value runtime`

Programs are compiled to native x86-64 or ARM64 code via QBE; there is no bytecode interpreter and no static-language compiler path. Proven integer-only locals and numeric loops can use native integer slots. For eligible side-effect-free integer worker functions, the compiler emits a guarded native specialization and dispatches to it only when the arguments are integers; all other calls use the ordinary dynamic implementation. This keeps the syntax and dynamic behavior unchanged while specializing predictable work. Dynamic allocations are retained until process exit to avoid reference cycles; long-running programs may retain unreachable values until shutdown.

`piskra check file.pis` performs a syntax check. Runtime name resolution and type behavior are dynamic.
