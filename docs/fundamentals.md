# Piskra fundamentals

[Documentation index](README.md) · [Functions and arrows](functions.md) · [Strings](strings.md) · [Full reference](language.md)

## 1. Build and run your first program

Piskra compiles dynamically typed `.pis` source to a native executable. It does not use an interpreter. You need a C compiler (`cc` or `clang`) and a C++17 toolchain (`g++` or `clang++`). The first build downloads the pinned QBE backend, so it needs a network connection.

From the repository root:

```sh
make release
./piskra --version
./piskra run examples/hello.pis
```

Create `hello.pis`:

```pis
name = "Piskra"
print("Hello, {name}!")
```

```sh
./piskra run hello.pis
./piskra check hello.pis               # parse and semantic checks, no executable
./piskra compile hello.pis -o hello    # create a native executable
./hello
```

Top-level statements run in order. Alternatively, define `def main() { ... }` or `function main() { ... }` as the entry point; do not mix an explicit `main` with top-level executable statements. The repository's [`examples/language_tour.pis`](../examples/language_tour.pis) is a runnable companion to this guide.

## 2. Values and variables

Assignment creates a binding; there are no `let` or `var` keywords. Values keep their runtime types, but a binding can be reassigned to a different type. Comments start with `--` or `#`. Semicolons are optional; the examples omit them. `print(a, b)` separates its arguments with a tab and adds a newline; interpolate a string if you want a different separator.

```pis
message = "hello"
message = 42              -- rebinding is allowed
active = true
missing = nil
items = [1, "two", nil]    -- heterogeneous list
user = {name: "Ada", age: 37}

print(type(42))           -- number (integers and floats share this runtime type)
print(type(active))       -- boolean
print(type(message))      -- number
print(type(items))        -- list
print(type(user))         -- map
print(type(missing))      -- nil
```

`nil` is the absence of a value; `null` is also accepted. `const` prevents reassignment and mutation through that binding, including nested containers. Optional annotations such as `count: Int = 3` are checks, not a separate static language mode; see the [reference](language.md#values-and-variables).

## 3. Operators and truthiness

| Kind       | Operators / behavior                                                                                                                        |
| ---------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| Arithmetic | `+`, `-`, `*`, `/`, `%` (remainder). Integer division between two integers truncates toward zero; `7 / 2` is `3`, while `7 / 2.0` is `3.5`. |
| Comparison | `==`, `!=`, `<`, `<=`, `>`, `>=`                                                                                                            |
| Logical    | `and`, `or`, `not` (also `&&`, `                                                                                                            |                         | `, `!`); `and`and`or` short-circuit and return booleans. |
| Membership | `in`: a key in a map, an element in a list, or a substring in a string.                                                                     |
| Assignment | `=`, `+=`, `-=`, `*=`, `/=`, `%=`                                                                                                           |
| Bitwise    | `&`, `                                                                                                                                      | `, `^`, `~`, `<<`, `>>` |
| Strings    | `..` concatenates and converts values to text; `+` also concatenates when either operand is a string. See [Strings](strings.md).            |

`nil`, `false`, numeric zero and the empty string `""` are falsy. Empty lists `[]` and maps `{}` are **truthy**. For an empty list, check `len(items) == 0` rather than `not items`.

```pis
print(7 / 2)                 -- 3
print(7 / 2.0)               -- 3.5
print("value: " .. 7)        -- value: 7
print("Ada" in ["Ada", "Lin"]) -- true
print("da" in "Ada")         -- true
print(not [])                -- false (an empty list is truthy)
```

## 4. Control flow

Blocks use `{ ... }`. There is no `then`, `do`, or `end` syntax. Conditions do not need parentheses.

```pis
score = 75
if score >= 90 {
    print("high")
} else if score >= 50 {
    print("pass")
} else {
    print("try again")
}

for i = 1, 3 {             -- 1, 2, 3: the upper bound is inclusive
    print(i)
}

for name in ["Ada", "Linus"] {
    print(name)
}

n = 0
while n < 3 {
    n += 1
    if n == 2 { continue }
    print(n)               -- 1, then 3
}
```

`break` exits a loop; `continue` starts the next iteration. `range(start, stop)` is different from the counter loop: it returns a list and **excludes** `stop`. `range(3)` returns `[0, 1, 2]`; `range(1, 4)` returns `[1, 2, 3]`.

## 5. Lists and maps

Lists are 1-based and can mix types. `len(items)` reports their size; the first element is `items[1]`, not `items[0]`. Reading an out-of-range list index returns `nil`. Lists and maps are shared: assignment or passing to a function does not deep-copy them; use `copy(value)` when you need independent nested data.

```pis
items = [1, "two", 3]
print(items[2])              -- two
push(items, 4)               -- mutates items
print(pop(items))            -- 4

user = {name: "Ada", active: true}
print(user.name)             -- Ada
print(user["name"])         -- Ada
print(user.missing)          -- nil
for key, value in user {
    print(key, value)
}

squares = [n * n for n in range(1, 5)]  -- [1, 4, 9, 16]
print(squares[3])            -- 9
```

Maps preserve insertion order and accept dynamic keys. Common free functions include `sort`, `reverse`, `slice`, `concat`, `keys`, `values`, `get`, `has`, `delete`, and `merge`. The [full reference](language.md#lists-and-maps) covers collection operations and dictionary comprehensions.

## 6. Functions and arrow syntax

Functions are values: store them, return them, pass them around, or write one where it is needed. `function name(...)` declares a named function; `function(...) { ... }` is anonymous. The `=>` spelling is also anonymous and supports both short expression bodies and brace-delimited statement bodies.

```pis
function greet(name = "world") { return "Hello, " .. name }

double = n => n * 2             -- expression body returns implicitly
add = (a, b) => a + b           -- use parentheses for several parameters
anonymous = function(n) { return n * 3 }

print(greet())                   -- Hello, world
print(double(21))                -- 42
print(add(2, 3))                 -- 5
print(anonymous(4))              -- 12
print(join(map([1, 2, 3], n => n * 2), ", ")) -- 2, 4, 6
```

A block-bodied arrow needs an explicit `return` to return a value. For a complete guide to callbacks, closures, defaults and variadic functions, see [Functions and arrow syntax](functions.md).

## 7. Strings

Strings are written with double or single quotes. Interpolation uses `{expression}`; `..` concatenates, and helpers such as `split`, `join`, `trim`, `replace` and `toUpper` are free functions, not methods.

```pis
name = trim("  Ada  ")
print("Hello, {name}!")                   -- Hello, Ada!
print(toUpper(name))                      -- ADA
print(join(split("red,green", ","), " / ")) -- red / green
print(replace("a-a", "a", "b"))           -- b-b
print(substring("Piskra", 1, 3))           -- Pis (end is inclusive)
print(indexOf("Piskra", "z"))              -- nil (not found)
```

String indexing is 1-based and byte-oriented, as are `len`, `substring`, and `indexOf` positions. `substring` is the string slicing helper; `slice` works on lists. See [Strings](strings.md) for the full helper table and Unicode caveats.

## 8. Errors and next steps

```pis
try {
    throw("something went wrong")
} catch e {
    print(e.type, e.message)     -- User something went wrong
} finally {
    print("always runs")
}
```

`catch` and `finally` are optional when the other is present; `catch { ... }` omits the error binding. Runtime errors are maps with `type` and `message`. `warn(message)` writes to stderr without raising.

Next: [Functions and arrows](functions.md), [Strings](strings.md), or the [full reference](language.md) for modules and concurrency.
