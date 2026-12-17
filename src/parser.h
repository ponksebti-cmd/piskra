#pragma once

#include <memory>
#include <string>
#include <vector>
#include "ast.h"
#include "util.h"
#include "lexer.h"

namespace piskra {

// Platform names usable as declaration tags (`windows function f() { ... }`)
// and as --platform values. The target defaults to the host OS.
std::string hostPlatformName();
bool isKnownPlatformName(const std::string& name);

class Parser {
public:
    Parser(const std::vector<Token>& tokens, const std::string& filename)
        : tokens_(tokens), file_(filename), targetPlatform_(hostPlatformName()) {}

    void setTargetPlatform(const std::string& target) { targetPlatform_ = target; }

    Program parseProgram();

private:
    const std::vector<Token>& tokens_;
    std::string file_;
    std::string targetPlatform_; // platform this compilation targets (compile-time selection)
    size_t pos_ = 0;
    // when true, an identifier followed by '{' does not start a block/map in
    // expression position (used for loop/if/while headers, whose '{' opens
    // the body block). Struct literals were removed from the language.
    bool noStructLit_ = false;

    // ---------- token utilities ----------
    const Token& peek() const { return tokens_[pos_]; }
    const Token& peekN(size_t n) const {
        return tokens_[pos_ + n < tokens_.size() ? pos_ + n : tokens_.size() - 1];
    }
    const Token& next() { return tokens_[pos_++]; }
    bool at(const std::string& text) const {
        const Token& t = peek();
        return (t.kind == TokKind::Sym || t.kind == TokKind::Ident) && t.text == text;
    }
    bool eat(const std::string& text) {
        if (at(text)) { pos_++; return true; }
        return false;
    }
    const Token& expect(const std::string& text) {
        if (!at(text)) failAt("expected '" + text + "' but found '" + peek().text + "'");
        return next();
    }
    [[noreturn]] void failAt(const std::string& msg) const;
    [[noreturn]] void failAt(const Token& t, const std::string& msg) const {
        throw CompileError(msg, t.pos);
    }

    // ---------- program ----------
    bool scanPlatformTags(std::vector<std::string>& tags, Pos& firstPos);
    void applyPlatformSelection(Program& prog, std::vector<StmtPtr>& scriptBody);
    FuncDef parseFuncDef();
    Param parseParam();
    TypeSpec parseTypeSpec();
    TypeSpec parseTypePrimary();
    TypeSpec parseTypePostfix();
    std::vector<StmtPtr> parseBlockContents();
    std::vector<StmtPtr> parseBlock();
    StmtPtr parseStmt();
    StmtPtr parseConstStmt(Pos pos);
    StmtPtr parseImportStmt(Pos pos, bool reexport = false);
    bool looksLikeImport() const;
    bool isExportStart() const;
    StmtPtr parseDestructureStmt(Pos pos, bool isConst = false);
    bool looksLikeDestructure(size_t at, bool allowSingle, size_t& after) const;
    StmtPtr parseIfStmt(Pos pos);
    StmtPtr parseWhileStmt(Pos pos);
    StmtPtr parseForStmt(Pos pos);
    StmtPtr parseReturnStmt(Pos pos);
    StmtPtr parseBreakStmt(Pos pos);
    StmtPtr parseContinueStmt(Pos pos);
    StmtPtr parseTryStmt(Pos pos);
    bool tryTypeAnnEndsExpr() const;
    StmtPtr parseAssign(ExprPtr target, const std::string& op, Pos start);

    // ---------- expressions ----------
    ExprPtr parseExpr();
    ExprPtr parseOr();
    ExprPtr parseAnd();
    ExprPtr parseEquality();
    ExprPtr parseRelational();
    ExprPtr parseShift();
    ExprPtr parseBitAnd();
    ExprPtr parseBitXor();
    ExprPtr parseBitOr();
    ExprPtr parseAdditive();
    ExprPtr parseMultiplicative();
    ExprPtr parseUnary();
    ExprPtr parsePostfix();
    ExprPtr parseAtom();
    ExprPtr parseArrayLit();
    ExprPtr parseMapLit();
    void parseComprehensionClauses(Expr& expr);
    ExprPtr parseFunctionExpr();
    ExprPtr parseArrowFunction();
    bool startsArrowFunction() const;
    ExprPtr makeExpr(ExprKind k, Pos p);
    ExprPtr makeBinary(const std::string& op, ExprPtr a, ExprPtr b, Pos p);
    ExprPtr makeUnary(const std::string& op, ExprPtr a, Pos p);
    ExprPtr parseStringToken(const Token& t);
    ExprPtr parseStringHole(const std::string& inner, Pos parentPos);

    // ---------- helpers ----------
    std::string decodeStringPart(const std::string& raw);
    static bool isKeyword(const std::string& text);
};

} // namespace piskra
