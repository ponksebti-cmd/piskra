#pragma once
#include "ast.h"

namespace piskra {

// Static semantic pass run by both `compile` and `check` after parsing.
// Piskra stays dynamically typed: unannotated code keeps runtime semantics.
// The checker only rejects programs whose error is provable at compile time:
//   * reassignment/mutation of `const` bindings (and passing a const value
//     to a known function that mutates that parameter),
//   * malformed or unknown type annotations, and values whose statically
//     known type provably does not match an annotation (annotated bindings,
//     parameters at known call sites, annotated returns, generic container
//     element/key/value positions),
//   * `break`/`continue` outside a loop, duplicate parameters,
//   * reads of names that are bound nowhere in the program (unless the
//     program uses globals(), which can invent bindings dynamically).
void checkProgram(Program& prog);

} // namespace piskra
