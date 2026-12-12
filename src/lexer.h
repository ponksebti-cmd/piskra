#pragma once

#include <string>
#include <vector>
#include "ast.h"

namespace piskra {

enum class TokKind { Ident, Num, Str, Sym, Eof };

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;       // source text of the token
    Pos pos;
};

std::vector<Token> lex(const std::string& source, const std::string& filename);

} // namespace piskra
