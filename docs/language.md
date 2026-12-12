# Piskra — language reference

Comments start with `--` (Lua-style); `#` remains accepted for existing programs.

## Values
Lua-style programs use tagged runtime values: numbers, strings, booleans, `nil`, lists, maps, and functions. A variable can hold any of them and can change type while the program runs. The legacy brace syntax still uses statically inferred `Int`, `Float`, `Bool`, `String`, homogeneous arrays, and annotated structs.

## Variables
- `name = value` — Lua-like first assignment creates a mutable local.
- `let name = value` — immutable binding.
- `var name = value` — mutable binding.
- In Lua-style programs, `name = value` creates a variable and later assignments may change its type (`x = 5; x = "hi"`).
- The legacy brace mode also accepts `let` and `var`; there the inferred type stays fixed and reassignment to another type is a compile-time error.

## Scripts (no `main` required)
Top-level statements execute in order. Piskra wraps them in a generated entry point, so a small program can just be:

```pis
name = "Piskra"
print("Hello, " + name + "!")
```

You can still use `def main()` when you want an explicit entry point. Do not combine it with top-level executable statements.

## Control flow
Lua-style blocks use `then`/`do` and close with `end`:

```pis
if score >= 90 then
    print("high")
else if score >= 50 then
    print("pass")
else
    print("fail")
end

for item in items do
    print(item)
end

for _ = 1, 5 do
    print("done")
end
```

- `if cond then ... else if ... else ... end`
- `while cond do ... end`
- `for x in array do ... end`
- Numeric loops: `for i = start, finish do ... end` (inclusive, step is `1`)
- `_` may be used to ignore the numeric loop counter.
- `and`, `or`, and `not` are logical operators. `!=`, `>`, `<`, `<=`, and `>=` are supported.
- `break` / `continue` inside loops
- The original `{ ... }`, `&&`, `||`, and `!` spellings remain accepted.

## Functions
```pis
function name(param, other)
    return param
end
```
- `function` is the Lua-style spelling; legacy `def name(...) { ... }` is also accepted.
- In Lua-style mode, params are ordinary dynamic values; annotations are optional and runtime values may change type.
- Functions are values: `op = plus_one`, `op(4)`, `apply(plus_one, 4)`, and anonymous `function(value) ... end` closures work.
- Closures capture their environment, and functions can be stored in lists/maps, passed, returned, nulled, and rebound.
- The legacy brace mode continues to infer and check concrete function signatures at compile time.
- `main` is optional. Top-level statements are wrapped into a generated entry point; alternatively, define `def main() { … }`.
- `break`/`continue` inside `if`/`else` branches still emits the rest of the loop body — that's correct, just slightly verbose.

## Lists and maps (Lua-style dynamic mode)
- `[10, "Ali", grade]` creates a heterogeneous, growable list.
- List indices start at `1`; `items[1]` reads/writes the first item.
- `items.add(value)`, `items.insert(index, value)`, `items.remove(value)`, and `items.removeAt(index)` mutate a list. `items.count` returns its length. `insert(0, value)` inserts at the front.
- `{ name = "Ali", age = 20 }` creates a map. Keys may be strings, numbers, or booleans; `nil` keys are rejected.
- Read/write with `user["name"]`, or use `user.name` for string keys. `user.remove(key)` and `user.count` are available.
- `for value in items do ... end` iterates list values. `for key, value in user ... end` iterates map entries in insertion order.
- The legacy brace compiler still provides homogeneous, zero-based `Array<T>` values.

## Structs
```pis
struct Point {
    x: Int,
    y: Float,
}
```
- Field annotations are required and must match the literal.
- Field access: `p.x`
- Assignment: `p.x = 1` (allowed on `var` structs)
- Struct literals: `Point { x: 1, y: 2 }`
- Structs are heap-allocated value objects; assigning a struct into a
  variable **deep-copies** it (String/Array fields retain).

## Strings
```pis
let s = "Hello, {name}!"          # interpolated
let t = "a" + "b"                 # concat (auto-stringify mixed operands)
print(s)                          # prints a string without newline prefix
```
- Interpolation syntax: `{expr}` — the expression must be String/Int/Float/Bool.
- Escape: `{{` and `}}` for literal braces.
- `str(x)` — convert any scalar to a string
- `len(s)` — character count
- Indexing strings is **not** supported in v1

## Operators
| Prec | Operators |
|------|-----------|
| 1 | `==` `!=` |
| 2 | `<` `>` `<=` `>=` |
| 3 | `<<` `>>` |
| 4 | `&` |
| 5 | `^` |
| 6 | `|` |
| 7 | `+` `-` |
| 8 | `*` `/` `%` |

- `&&` `||` — logical (both sides are evaluated)
- `=`, `+=`, `-=`, `*=`, `/=`, `%=`
- `!` `~` `-` (unary)

## Built-ins and calls
- Calls use parentheses: `grade(score)`. For convenience, `print value` and `print key, value` are also accepted.
- `print` accepts any number of values and separates them with tabs. `print`, `len`, `str`, `int`, and `float` are ordinary function values in dynamic mode and can be rebound.
- Calling a non-function (including `nil`) is a runtime error.

## Runtime and compilation
Lua-style programs lower to QBE IL that calls operations over tagged `PValue` objects. QBE emits native assembly, which is linked with the C runtime using the platform C compiler; the source program is never translated to C. This is compiled code, not a bytecode interpreter. Closures hold references to lexical environments, so captured variables remain mutable.

Dynamic allocations use a process-lifetime arena and are reclaimed on process exit. This naturally handles cycles between maps and closures, but long-running, allocation-heavy programs currently retain unreachable objects until exit. Both language modes use QBE for native code generation; brace-style programs additionally use compiler-managed reference counting.

## Examples
See `examples/` for runnable programs (hello, fizzbuzz, fibonacci, structs).
