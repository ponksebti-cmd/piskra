# Piskra — language reference

## Values
- `Int` — signed 64-bit
- `Float` — IEEE-754 double
- `Bool` — `true` / `false`
- `String` — UTF-8 text
- `Array<T>` — dynamically-growing arrays of scalars/Strings
- `struct` — value-type with named fields

## Variables
- `let name = value` — immutable binding
- `var name = value` — mutable binding

Assignment requires `var`. `let` values cannot be reassigned — this is
checked at typecheck time.

## Control flow
- `if cond { … } else if cond { … } else { … }`
- `while cond { … }`
- `for x in array { … }`
- `break` / `continue` inside loops

## Functions
```pis
def name(param: Type, other: Type) -> ReturnType {
    return value
}
```
- Annotations are required on every parameter.
- Unannotated return types are inferred from the body.
- Recursion is supported.
- `main` void or `Int`, no arguments: `def main() { … return 0 }`
- `break`/`continue` inside `if`/`else` branches still emits the rest of
  the loop body — that's correct, just slightly verbose.

## Collections
- `[a, b, c]` — array literal
- `arr[i]` — index read / safe read
- `arr[i] = v` — index write (bounds-checked at runtime)
- `push(arr, v)` — append (grows the array)
- `pop(arr)` — remove the last element
- `len(arr)` — element count
- `for x in arr { … }`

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

## Built-ins
| Builtin | Example | Notes |
|---------|---------|-------|
| `print(x)` | `print(42)` | scalars and strings |
| `len(x)` | `len([1,2])` | array or string length |
| `push(arr, v)` | | array element append |
| `pop(arr)` | | last element (String elements transfer ownership) |
| `int(x)` | `int(3.7)` → 3 | Int / Float / Bool / String inputs |
| `float(x)` | `float("3.5")` → 3.5 | Int / Bool / String inputs |
| `str(x)` | `str(3)` → "3" | scalars |

## Memory model (v1)
- `let`/`var` bindings for reference types retain the object.
- A fresh value adopted by a binding transfers ownership.
- A borrowed value bound into a slot retains.
- Struct release walks fields, releases String/Array fields, then frees.
- Arrays of Strings retain elements on push and release them on release.
- Variables in the same scope release in reverse order on scope exit.

## Examples
See `examples/` for runnable programs (hello, fizzbuzz, fibonacci, structs).
