#pragma once

#include <stdexcept>
#include <string>
#include "ast.h"

namespace piskra {

// A compilation error with source position. Throw from anywhere in the pipeline.
struct CompileError : std::runtime_error {
    Pos pos;
    CompileError(std::string msg, Pos p = {})
        : std::runtime_error(msg), pos(std::move(p)) {}
};

// Simple error counter (we report the first error; collecting more helps UX
// later but keeps the implementation small).
[[noreturn]] inline void fail(const std::string& msg, Pos p) {
    throw CompileError(msg, p);
}

#define PIKRAE_FAIL(msg) ::piskra::fail(msg, {0, 0})

#define PIKRAE_POS_FAIL(msg, pos) ::piskra::fail(msg, pos)

} // namespace piskra
