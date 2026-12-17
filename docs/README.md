# Piskra documentation

Piskra is a small, dynamically typed language compiled to native code. Start with the fundamentals if you are new; the guides below use runnable `.pis` examples and explain the parts that are easy to miss.

| Read                                                              | What you will learn                                                                                                     |
| ----------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------- |
| [Fundamentals](fundamentals.md)                                   | Install and run a script, values and variables, operators, control flow, lists, maps, and errors.                       |
| [Functions and arrow syntax](functions.md)                        | Named and anonymous functions, `=>`, implicit vs explicit return, closures, defaults, and callbacks.                    |
| [Strings](strings.md)                                             | Interpolation, concatenation, searching, splitting, joining, trimming, replacement, case conversion, and byte indexing. |
| [Full language reference](language.md)                            | The complete syntax and modules: annotations, concurrency, HTTP, JSON, files, native modules, and more.                 |
| [Publish on GitHub Pages](github-pages.md)                        | Deploy only the static website from this same repository and verify the public URL.                                     |
| [Language and runtime overview](language_and_runtime_overview.md) | Implementation, dynamic value model, memory, optimization, and historical performance notes.                            |

## Try it from the repository root

```sh
make release
./piskra run examples/language_tour.pis
./piskra run examples/strings.pis
```

The [website guide](../website/docs.html) is also available from `npm run dev` at port 3000. It includes copyable examples and links to the language topics.

## A quick taste

```pis
-- Anonymous functions are values; arrows are a shorter spelling.
double = n => n * 2
print((function(n) { return n * 2 })(21))  -- 42
print(join(map([1, 2, 3], double), ", "))  -- 2, 4, 6

-- String helpers are free functions, not methods.
name = trim("  Ada  ")
print("Hello, {toUpper(name)}!")             -- Hello, ADA!
```
