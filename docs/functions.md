# Functions, anonymous functions, and arrow syntax

[Documentation index](README.md) · [Fundamentals](fundamentals.md) · [Strings](strings.md) · [Full reference](language.md#functions-and-concurrency)

Functions are **first-class values**: you can assign them to variables, store them in lists or maps, pass them as arguments, return them from other functions, and call them later. Piskra provides named declarations, anonymous `function` expressions, and the shorter `=>` arrow syntax.

## Named functions

Use `function name(parameters) { ... }` (or `def name(parameters) { ... }`) at the top level. A function without an explicit return value returns `nil`.

```pis
function greet(name) {
    return "Hello, " .. name .. "!"
}

def add(a, b) { return a + b }

print(greet("Ada"))  -- Hello, Ada!
print(add(2, 3))     -- 5
```

## Anonymous functions

An anonymous function is a function expression with no declaration name. It is useful when a callback is only needed once or when you want to return a function from another function. The body uses braces and needs an explicit `return` if it should return a value.

```pis
triple = function(n) { return n * 3 }
print(triple(7))                 -- 21
print((function(n) { return n * 2 })(21)) -- 42

callbacks = [function(n) { return n + 1 }, function(n) { return n * 2 }]
print(callbacks[1](5))           -- 6
print(callbacks[2](5))           -- 10
```

Unlike a named declaration, an anonymous expression can appear in an assignment, an argument list, a collection, or a `return` expression. The `function` keyword is not followed by a name; `function(n) { ... }` is anonymous, while `function name(n) { ... }` declares a name. Named `function` and `def` declarations are top-level; to give a function a local name inside another function, assign an anonymous function to a binding. For a zero-argument anonymous function, write `function() { ... }`.

## Arrow syntax (`=>`)

Arrows are a compact spelling for anonymous functions. The expression body returns automatically; the block body does not. When a block body should return a value, write `return` explicitly.

| Form                                 | Example                   | Returns |
| ------------------------------------ | ------------------------- | ------- |
| One parameter, no parentheses needed | `n => n * 2`              | `n * 2` |
| One parameter with parentheses       | `(n) => n * 2`            | `n * 2` |
| Several parameters                   | `(a, b) => a + b`         | `a + b` |
| No parameters                        | `() => 42`                | `42`    |
| Block body                           | `(n) => { return n * 2 }` | `n * 2` |
| Block without `return`               | `(n) => { print(n) }`     | `nil`   |

```pis
square = n => n * n
add = (a, b) => a + b
answer = () => 42
summarize = (a, b) => {
    total = a + b
    return "total: " .. total
}

print(square(6))       -- 36
print(add(2, 3))      -- 5
print(answer())        -- 42
print(summarize(2, 3)) -- total: 5
```

An arrow is an expression: you can use it as a callback directly. For an immediately invoked arrow, wrap the arrow in parentheses before calling it: `((n) => n * 2)(21)`.

## Defaults and optional annotations

Defaults are evaluated only when an argument is omitted, in declaration order; later defaults can reference earlier parameters. Required parameters cannot follow a default. The same rules apply to anonymous functions and arrows. Optional type annotations can be used on parameters and return values without changing the dynamic language model.

```pis
function greet(name = "world") { return "Hello, " .. name }
add = (a = 2, b = a + 1) => a + b
scaled = (n: Int): Int => n * 2

print(greet())         -- Hello, world
print(add())           -- 5
print(scaled(21))      -- 42
```

Named and `function(...)` expressions also support variadic `...` as the final parameter. The extra arguments are available as a list named `...`. Arrow parameters do not support the variadic spelling; use `function(...)` when you need it.

```pis
collect = function(first, ...) { return ... }
print(len(collect(1, 2, 3))) -- 2
```

## Closures

A closure captures its lexical environment by reference. If the function returns a closure that uses a local variable, that closure can still read and update the variable after the outer call returns.

```pis
function makeCounter(start) {
    count = start
    return () => {
        count += 1
        return count
    }
}

next = makeCounter(10)
print(next()) -- 11
print(next()) -- 12
```

## Passing functions as callbacks

Pass the function **value**, not the result of calling it: `map(items, double)` calls `double` for each item; `map(items, double())` calls it immediately and passes its return value instead. `map`, `filter`, `reduce`, `any` and `all` are free functions. `reduce` requires an initial accumulator.

```pis
values = [1, 2, 3, 4]
print(join(map(values, n => n * 2), ", "))        -- 2, 4, 6, 8
print(join(filter(values, n => n % 2 == 0), ", ")) -- 2, 4
print(reduce(values, (acc, n) => acc + n, 0))       -- 10
print(any(values, n => n > 3))                       -- true
print(all(values, n => n > 0))                       -- true
```

Normal arguments share mutable lists and maps; use `copy(value)` when you need a deep copy. See [Fundamentals](fundamentals.md#5-lists-and-maps) for collection behavior and the [full reference](language.md#functions-and-concurrency) for concurrency and extension methods.
