# Strings and string manipulation

[Documentation index](README.md) · [Fundamentals](fundamentals.md) · [Functions and arrows](functions.md) · [Full reference](language.md#strings-operators-and-built-ins)

Strings are written with double or single quotes. Piskra includes interpolation, concatenation, searching, splitting and joining, trimming, replacement, case conversion, repetition, and 1-based byte indexing. The helpers below are **free functions**: use `trim(text)`, not `text.trim()`. There is no module to import for them.

## Interpolation and concatenation

Use `{expression}` for interpolation. The expression can be a variable, a call, or a calculation. `..` concatenates and converts values to text; `+` also concatenates when either operand is a string. `str(value)` explicitly converts a value to a string. `concat(a, b)` takes two strings (or two lists) and does not implicitly convert other values.

```pis
name = "Ada"
print("Hello, {name}!")           -- Hello, Ada!
print('2 + 3 = {2 + 3}')         -- 2 + 3 = 5
print("Hello, {toUpper(name)}!")  -- Hello, ADA!
print("count: " .. 3)             -- count: 3
print("A" + "B")                 -- AB
print(concat("A", "B"))          -- AB
print(str(42))                    -- 42 (text)
```

To print a literal `{name}` with the current interpolation escape, write `"{{name}"`: the doubled opening brace escapes the opening delimiter and the single closing brace stays literal. `\n`, `\t`, and `\\` are newline, tab, and backslash escapes.

## String helper quick reference

| Function                          | Example                         | Result                                                                 |
| --------------------------------- | ------------------------------- | ---------------------------------------------------------------------- |
| `len(text)`                       | `len("Piskra")`                 | `6` (bytes)                                                            |
| `text[index]`                     | `"Piskra"[1]`                   | `"P"`; out-of-range reads return `nil`                                 |
| `substring(text, from, to)`       | `substring("Piskra", 1, 3)`     | `"Pis"`; `from` and `to` are 1-based and inclusive                     |
| `indexOf(text, needle)`           | `indexOf("banana", "ana")`      | `2`; returns `nil` if not found                                        |
| `needle in text`                  | `"isk" in "Piskra"`             | `true`; literal, case-sensitive containment                            |
| `startsWith(text, prefix)`        | `startsWith("Piskra", "Pi")`    | `true`                                                                 |
| `endsWith(text, suffix)`          | `endsWith("notes.pis", ".pis")` | `true`                                                                 |
| `split(text, separator)`          | `split("a,b,c", ",")`           | `["a", "b", "c"]`                                                      |
| `join(list, separator)`           | `join(["a", "b", "c"], "-")`    | `"a-b-c"`; separator defaults to `""`                                  |
| `trim(text)`                      | `trim("  Ada  ")`               | `"Ada"`                                                                |
| `replace(text, from, to)`         | `replace("a-a", "a", "b")`      | `"b-b"`; replaces all literal, non-overlapping matches                 |
| `toLower(text)` / `toUpper(text)` | `toLower("PISKRA")`             | `"piskra"` (ASCII case conversion)                                     |
| `repeat(text, count)`             | `repeat("ha", 3)`               | `"hahaha"`; a count of zero or less gives `""`                         |
| `ord(text, index)`                | `ord("ABC", 2)`                 | `66`; `index` defaults to `1`, out of range gives `nil`                |
| `chr(byte)`                       | `chr(65)`                       | `"A"`; range `0`–`255`, but `chr(0)` currently returns an empty string |

## Searching and extracting

Indexes are **1-based**; the first byte is position `1`. `indexOf` returns the position of the first literal match, or `nil` (not `0`) when it is missing. `substring(text)` defaults to the entire string; `substring(text, from)` goes to the end. Its end is inclusive; positions outside the string are clamped, and an empty range returns `""`. The free `slice` function is for **lists**, not strings.

```pis
text = "Piskra"
print(text[1])                 -- P
print(text[0])                 -- nil
print(substring(text, 2))      -- iskra
print(substring(text, 2, 4))   -- isk
print(indexOf(text, "sk"))     -- 3
print(indexOf(text, "z"))      -- nil
print("isk" in text)           -- true
print(startsWith(text, "pi"))  -- false (case-sensitive)
```

## Splitting, joining, trimming and replacing

`split` preserves empty fields and uses literal separators, not regular expressions. An empty separator splits into individual bytes. `join` converts list items to text. `trim` removes ASCII whitespace from both ends (space, tab, newline, carriage return, vertical tab and form feed); it does not remove whitespace in the middle. `replace` replaces every non-overlapping match; an empty `from` leaves the input unchanged.

```pis
raw = "  red,green,blue  "
colors = split(trim(raw), ",")
print(join(colors, " / "))              -- red / green / blue
print(join(split("a,,b", ","), "|"))    -- a||b
print(join(split("ABC", ""), "-"))      -- A-B-C
print(replace("one one", "one", "two")) -- two two
print(replace("abc", "", "!"))          -- abc
```

## Byte indexing, mutation and Unicode

Piskra strings are byte-oriented: `len`, bracket indexing, `substring`, `indexOf`, `ord`, and `split(text, "")` operate on bytes, not Unicode code points or grapheme clusters. `toLower`/`toUpper` transform ASCII letters only; `chr` accepts `0`–`255`, not Unicode code points. The current `chr(0)` returns an empty string (`len(chr(0)) == 0`); do not rely on it to produce a NUL byte. For a non-ASCII string, slicing by arbitrary byte offsets can split a UTF-8 sequence; do not treat it as a Unicode-aware slicing API.

String helper operations such as `replace`, `trim`, and `substring` produce a new string; they do not change the input. Bracket assignment is different: `text[index] = replacement` mutates the existing string and writes the first byte of the replacement (an empty replacement writes a NUL byte). Assigning a string to another binding shares the same value, so that mutation can be observed through an alias; use `copy(text)` when you need an independent string. An out-of-range string write raises an `Index` error.

```pis
original = "cat"
alias = original
original[1] = "b"
print(alias)              -- bat
independent = copy(original)
original[2] = "o"
print(independent)        -- bat
print(original)           -- bot
```

For a runnable version, see [`examples/strings.pis`](../examples/strings.pis).
