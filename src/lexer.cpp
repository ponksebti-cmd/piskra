#include "lexer.h"
#include "util.h"

#include <cctype>
#include <cstring>

namespace piskra {

static bool isIdentStart(char c) {
    return std::isalpha((unsigned char)c) || c == '_';
}
static bool isIdentChar(char c) {
    return std::isalnum((unsigned char)c) || c == '_';
}
static bool isDigit(char c) { return std::isdigit((unsigned char)c); }

static const char* longestSymbol(const std::string& s, int pos) {
    // Returns the longest symbol starting at pos, or nullptr.
    static const char* syms[] = {
        "=>", "==", "!=", "<=", ">=", "&&", "||", "<<", ">>",
        "+=", "-=", "*=", "/=", "%=", "->",
        "=", "!", "<", ">", "&", "|", "^", "~", "+", "-",
        "*", "/", "%", ":", ",", ";", "...", "..", ".", "{", "}", "(", ")", "[", "]",
        "?",
    };
    for (const char* sym : syms) {
        size_t len = std::strlen(sym);
        if ((size_t)(s.size() - pos) >= len && s.substr(pos, len) == sym)
            return sym;
    }
    return nullptr;
}

std::vector<Token> lex(const std::string& source, const std::string& filename) {
    std::vector<Token> tokens;
    size_t i = 0, n = source.size();
    int line = 1, col = 1;

    auto pos = [&]() { return Pos{line, col, filename}; };

    while (i < n) {
        char c = source[i];

        // whitespace
        if (c == ' ' || c == '\t' || c == '\r') {
            i++; col++; continue;
        }
        if (c == '\n') {
            i++; line++; col = 1; continue;
        }

        // comments: Lua-style `--` and legacy `#`
        if (c == '#' || (c == '-' && i + 1 < n && source[i + 1] == '-')) {
            while (i < n && source[i] != '\n') { i++; col++; }
            continue;
        }

        // identifiers / keywords
        if (isIdentStart(c)) {
            int startLine = line, startCol = col;
            size_t start = i;
            while (i < n && isIdentChar(source[i])) { i++; col++; }
            std::string text = source.substr(start, i - start);
            tokens.push_back({TokKind::Ident, text, {startLine, startCol, filename}});
            continue;
        }

        // numbers
        if (c == '0' && i + 1 < n && (source[i + 1] == 'x' || source[i + 1] == 'X')) {
            // hex literal: 0x...
            int startLine = line, startCol = col;
            size_t start = i;
            (void)start;
            i += 2; col += 2;
            while (i < n && (isDigit(source[i]) || (source[i] >= 'a' && source[i] <= 'f') || (source[i] >= 'A' && source[i] <= 'F'))) {
                i++; col++;
            }
            std::string text = source.substr(start, i - start);
            tokens.push_back({TokKind::Num, text, {startLine, startCol, filename}});
            continue;
        }
        if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(source[i + 1]))) {
            int startLine = line, startCol = col;
            size_t start = i;
            bool isFloat = false;
            while (i < n && (isDigit(source[i]) || source[i] == '.')) {
                if (source[i] == '.') isFloat = true;
                i++; col++;
            }
            if (i < n && (source[i] == 'e' || source[i] == 'E')) {
                // lookahead: exponent
                size_t save = i; int saveCol = col;
                i++; col++;
                if (i < n && (source[i] == '+' || source[i] == '-')) { i++; col++; }
                if (i < n && isDigit(source[i])) {
                    isFloat = true;
                    while (i < n && isDigit(source[i])) { i++; col++; }
                } else {
                    i = save; col = saveCol; // not an exponent
                }
            }
            std::string text = source.substr(start, i - start);
            (void)isFloat;
            tokens.push_back({TokKind::Num, text, {startLine, startCol, filename}});
            continue;
        }

        // strings
        if (c == '"' || c == '\'') {
            int startLine = line, startCol = col;
            char quote = c;
            bool unterminated = true;
            std::string raw;
            i++; col++;
            while (i < n) {
                char cc = source[i];
                if (cc == '\\') {
                    // keep escape sequence raw (parser decodes text parts)
                    raw.push_back(cc);
                    if (i + 1 < n) { raw.push_back(source[i + 1]); i += 2; col += 2; }
                    else { i++; col++; }
                    continue;
                }
                if (cc == quote) {
                    i++; col++;
                    unterminated = false;
                    break;
                }
                if (cc == '\n') {
                    line++; col = 1;
                } else {
                    col++;
                }
                raw.push_back(cc);
                i++;
            }
            if (unterminated) {
                fail("unterminated string", {startLine, startCol, filename});
            }
            tokens.push_back({TokKind::Str, raw, {startLine, startCol, filename}});
            continue;
        }

        // symbols
        const char* sym = longestSymbol(source, i);
        if (sym) {
            std::string text(sym);
            Pos p{line, col, filename};
            i += text.size(); col += (int)text.size();
            tokens.push_back({TokKind::Sym, text, p});
            continue;
        }

        // unknown
        fail(std::string("unexpected character '") + c + "'", pos());
    }

    tokens.push_back({TokKind::Eof, "", pos()});
    return tokens;
}

} // namespace piskra
