#include "parser.h"
#include "util.h"

#include <cstdlib>

namespace piskra {

bool Parser::isKeyword(const std::string& text) {
    return text == "let" || text == "var" || text == "struct" || text == "def" ||
           text == "if" || text == "else" || text == "while" || text == "for" ||
           text == "in" || text == "return" || text == "break" || text == "continue";
}

void Parser::failAt(const std::string& msg) const {
    failAt(peek(), msg);
}

ExprPtr Parser::makeExpr(ExprKind k, Pos p) {
    return std::make_unique<Expr>(k, std::move(p));
}

ExprPtr Parser::makeBinary(const std::string& op, ExprPtr a, ExprPtr b, Pos p) {
    auto e = makeExpr(ExprKind::Binary, p);
    e->op = op;
    e->a = std::move(a);
    e->b = std::move(b);
    return e;
}

ExprPtr Parser::makeUnary(const std::string& op, ExprPtr a, Pos p) {
    auto e = makeExpr(ExprKind::Unary, p);
    e->op = op;
    e->a = std::move(a);
    return e;
}

// ---------- program ----------
Program Parser::parseProgram() {
    Program prog;
    prog.file = file_;
    while (peek().kind != TokKind::Eof) {
        const std::string& text = peek().text;
        if (text == "struct") {
            prog.structs.push_back(parseStructDef());
        } else if (text == "def") {
            prog.funcs.push_back(parseFuncDef());
        } else {
            failAt("expected 'struct' or 'def'");
        }
    }
    return prog;
}

// ---------- struct ----------
StructDef Parser::parseStructDef() {
    Token kw = next(); // 'struct'
    if (peek().kind != TokKind::Ident) failAt("expected struct name");
    std::string name = next().text;
    if (isKeyword(name)) failAt("'" + name + "' is a keyword and cannot be used as a struct name");
    StructDef sd;
    sd.name = name;
    sd.pos = kw.pos;
    expect("{");
    if (!at("}")) {
        for (;;) {
            if (peek().kind != TokKind::Ident || isKeyword(peek().text))
                failAt("expected field name");
            StructField f;
            f.pos = peek().pos;
            f.name = next().text;
            expect(":");
            f.typeAnn = parseTypeAnn();
            sd.fields.push_back(f);
            if (at(",")) { next(); if (at("}")) break; continue; }
            break;
        }
    }
    expect("}");
    return sd;
}

// ---------- functions ----------
FuncDef Parser::parseFuncDef() {
    Token kw = next(); // 'def'
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected function name");
    std::string name = next().text;
    FuncDef fd;
    fd.name = name;
    fd.pos = kw.pos;
    expect("(");
    if (!at(")")) {
        for (;;) {
            fd.params.push_back(parseParam());
            if (at(",")) {
                next();
                if (at(")")) break;
                continue;
            }
            break;
        }
    }
    expect(")");
    if (at("->")) {
        next();
        fd.returnTypeAnn = parseTypeAnn();
    }
    fd.body = parseBlock();
    return fd;
}

Param Parser::parseParam() {
    Param p;
    p.pos = peek().pos;
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected parameter name");
    p.name = next().text;
    if (at(":")) {
        next();
        p.typeAnn = parseTypeAnn();
    }
    return p;
}

std::string Parser::parseTypeAnn() {
    // IDENT  |  Array< TYPE >
    if (peek().kind == TokKind::Ident && peek().text == "Array" && peekN(1).text == "<") {
        next();
        expect("<");
        std::string inner = parseTypeAnn();
        expect(">");
        return "Array<" + inner + ">";
    }
    if (peek().kind != TokKind::Ident || isKeyword(peek().text))
        failAt("expected a type name");
    return next().text;
}

// ---------- blocks & statements ----------
std::vector<StmtPtr> Parser::parseBlockContents() {
    std::vector<StmtPtr> stmts;
    while (!at("}")) {
        if (peek().kind == TokKind::Eof) failAt("unterminated block: missing '}'");
        stmts.push_back(parseStmt());
    }
    return stmts;
}

std::vector<StmtPtr> Parser::parseBlock() {
    expect("{");
    auto stmts = parseBlockContents();
    expect("}");
    return stmts;
}

StmtPtr Parser::parseStmt() {
    const Token& t = peek();
    if (t.kind == TokKind::Ident) {
        const std::string& kw = t.text;
        if (kw == "let") { next(); return parseLetStmt(t.pos); }
        if (kw == "var") { next(); return parseVarStmt(t.pos); }
        if (kw == "if") { next(); return parseIfStmt(t.pos); }
        if (kw == "while") { next(); return parseWhileStmt(t.pos); }
        if (kw == "for") { next(); return parseForStmt(t.pos); }
        if (kw == "return") { next(); return parseReturnStmt(t.pos); }
        if (kw == "break") { next(); return parseBreakStmt(t.pos); }
        if (kw == "continue") { next(); return parseContinueStmt(t.pos); }
    }
    // expression statement (with optional assignment)
    Pos start = t.pos;
    ExprPtr expr = parseExpr();
    if (at("=") || at("+=") || at("-=") || at("*=") || at("/=") || at("%=")) {
        std::string op = next().text;
        return parseAssign(std::move(expr), op, start);
    }
    auto stmt = std::make_unique<Stmt>(StmtKind::ExprStmt, start);
    stmt->expr = std::move(expr);
    return stmt;
}

StmtPtr Parser::parseAssign(ExprPtr target, const std::string& op, Pos start) {
    bool isVarLike = target->kind == ExprKind::Ident ||
                     target->kind == ExprKind::Field ||
                     target->kind == ExprKind::Index;
    if (!isVarLike)
        failAt("invalid assignment target (expected a variable, field or index)");
    auto stmt = std::make_unique<Stmt>(op == "=" ? StmtKind::Assign : StmtKind::CompoundAssign, start);
    stmt->target = std::move(target);
    stmt->op = op;
    stmt->expr = parseExpr();
    return stmt;
}

StmtPtr Parser::parseLetStmt(Pos pos) {
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected variable name");
    auto stmt = std::make_unique<Stmt>(StmtKind::Let, pos);
    stmt->name = next().text;
    if (at(":")) {
        next();
        stmt->typeAnn = parseTypeAnn();
    }
    expect("=");
    stmt->expr = parseExpr();
    if (at("=") || at("+=") || at("-=") || at("*=") || at("/=") || at("%="))
        failAt("invalid syntax");
    return stmt;
}

StmtPtr Parser::parseVarStmt(Pos pos) {
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected variable name");
    auto stmt = std::make_unique<Stmt>(StmtKind::Var, pos);
    stmt->name = next().text;
    if (at(":")) {
        next();
        stmt->typeAnn = parseTypeAnn();
    }
    expect("=");
    stmt->expr = parseExpr();
    if (at("=") || at("+=") || at("-=") || at("*=") || at("/=") || at("%="))
        failAt("invalid syntax");
    return stmt;
}

StmtPtr Parser::parseIfStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::If, pos);
    noStructLit_ = true;
    stmt->expr = parseExpr();
    noStructLit_ = false;
    stmt->body = parseBlock();
    if (eat("else")) {
        if (at("if")) {
            next();
            stmt->elseBody.push_back(parseIfStmt(peek().pos));
        } else {
            stmt->elseBody = parseBlock();
        }
    }
    return stmt;
}

StmtPtr Parser::parseWhileStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::While, pos);
    noStructLit_ = true;
    stmt->expr = parseExpr();
    noStructLit_ = false;
    stmt->body = parseBlock();
    return stmt;
}

StmtPtr Parser::parseForStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::For, pos);
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected loop variable");
    stmt->name = next().text;
    if (!at("in")) failAt("expected 'in'");
    next();
    noStructLit_ = true;
    stmt->expr2 = parseExpr();
    noStructLit_ = false;
    stmt->body = parseBlock();
    return stmt;
}

StmtPtr Parser::parseReturnStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::Return, pos);
    if (at("}") || peek().kind == TokKind::Eof) {
        stmt->expr = nullptr;
    } else {
        stmt->expr = parseExpr();
    }
    return stmt;
}

StmtPtr Parser::parseBreakStmt(Pos pos) {
    return std::make_unique<Stmt>(StmtKind::Break, pos);
}

StmtPtr Parser::parseContinueStmt(Pos pos) {
    return std::make_unique<Stmt>(StmtKind::Continue, pos);
}


// ---------- expressions ----------
ExprPtr Parser::parseExpr() {
    return parseOr();
}

ExprPtr Parser::parseOr() {
    ExprPtr lhs = parseAnd();
    while (at("||")) {
        next();
        auto rhs = parseAnd();
        lhs = makeBinary("||", std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseAnd() {
    ExprPtr lhs = parseEquality();
    while (at("&&")) {
        next();
        auto rhs = parseEquality();
        lhs = makeBinary("&&", std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseEquality() {
    ExprPtr lhs = parseRelational();
    for (;;) {
        if (at("==") || at("!=")) {
            std::string op = next().text;
            auto rhs = parseRelational();
            lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhs->pos);
        } else break;
    }
    return lhs;
}

ExprPtr Parser::parseRelational() {
    ExprPtr lhs = parseShift();
    for (;;) {
        if (at("<") || at("<=") || at(">") || at(">=")) {
            std::string op = next().text;
            auto rhs = parseShift();
            lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhs->pos);
        } else break;
    }
    return lhs;
}

ExprPtr Parser::parseShift() {
    ExprPtr lhs = parseBitAnd();
    while (at("<<") || at(">>")) {
        std::string op = next().text;
        auto rhs = parseBitAnd();
        lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseBitAnd() {
    ExprPtr lhs = parseBitXor();
    while (at("&")) {
        next();
        auto rhs = parseBitXor();
        lhs = makeBinary("&", std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseBitXor() {
    ExprPtr lhs = parseBitOr();
    while (at("^")) {
        next();
        auto rhs = parseBitOr();
        lhs = makeBinary("^", std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseBitOr() {
    ExprPtr lhs = parseAdditive();
    while (at("|")) {
        next();
        auto rhs = parseAdditive();
        lhs = makeBinary("|", std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseAdditive() {
    ExprPtr lhs = parseMultiplicative();
    while (at("+") || at("-")) {
        std::string op = next().text;
        auto rhs = parseMultiplicative();
        lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseMultiplicative() {
    ExprPtr lhs = parseUnary();
    while (at("*") || at("/") || at("%")) {
        std::string op = next().text;
        auto rhs = parseUnary();
        lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhs->pos);
    }
    return lhs;
}

ExprPtr Parser::parseUnary() {
    if (at("!") || at("-") || at("~")) {
        Token t = next();
        auto operand = parseUnary();
        return makeUnary(t.text, std::move(operand), t.pos);
    }
    return parsePostfix();
}

ExprPtr Parser::parsePostfix() {
    ExprPtr expr = parseAtom();
    for (;;) {
        if (at(".")) {
            next();
            if (peek().kind != TokKind::Ident || isKeyword(peek().text))
                failAt("expected field name");
            auto field = makeExpr(ExprKind::Field, peek().pos);
            field->a = std::move(expr);
            field->name = next().text;
            expr = std::move(field);
            continue;
        }
        if (at("(") && expr->kind == ExprKind::Ident) {
            // named function call
            Pos callPos = peek().pos;
            next();
            auto call = makeExpr(ExprKind::Call, callPos);
            call->name = expr->name;
            if (!at(")")) {
                for (;;) {
                    call->args.push_back(parseExpr());
                    if (at(",")) { next(); continue; }
                    break;
                }
            }
            expect(")");
            expr = std::move(call);
            continue;
        }
        if (at("[")) {
            next();
            auto idx = makeExpr(ExprKind::Index, expr->pos);
            idx->a = std::move(expr);
            idx->b = parseExpr();
            expect("]");
            expr = std::move(idx);
            continue;
        }
        break;
    }
    return expr;
}

ExprPtr Parser::parseAtom() {
    const Token& t = peek();
    if (t.kind == TokKind::Num) {
        next();
        bool isFloat = false;
        for (char c : t.text) {
            if (c == '.' || c == 'e' || c == 'E') isFloat = true;
        }
        if (t.text.size() >= 2 && (t.text.substr(0, 2) == "0x" || t.text.substr(0, 2) == "0X")) {
            auto e = makeExpr(ExprKind::IntLit, t.pos);
            e->intVal = std::strtoll(t.text.substr(2).c_str(), nullptr, 16);
            return e;
        }
        if (isFloat) {
            auto e = makeExpr(ExprKind::FloatLit, t.pos);
            e->floatVal = std::stod(t.text);
            return e;
        }
        auto e = makeExpr(ExprKind::IntLit, t.pos);
        e->intVal = std::strtoll(t.text.c_str(), nullptr, 10);
        return e;
    }
    if (t.kind == TokKind::Str) {
        next();
        return parseStringToken(t);
    }
    if (t.kind == TokKind::Sym && t.text == "(") {
        next();
        auto inner = parseExpr();
        expect(")");
        return inner;
    }
    if (t.kind == TokKind::Sym && t.text == "[") {
        return parseArrayLit();
    }
    if (t.kind == TokKind::Ident) {
        if (t.text == "true") {
            next();
            auto e = makeExpr(ExprKind::BoolLit, t.pos);
            e->boolVal = true;
            return e;
        }
        if (t.text == "false") {
            next();
            auto e = makeExpr(ExprKind::BoolLit, t.pos);
            e->boolVal = false;
            return e;
        }
        if (isKeyword(t.text)) failAt("expected expression, found keyword '" + t.text + "'");
        // struct literal: Name { ... }
        if (!noStructLit_ && peekN(1).text == "{") {
            next();
            return parseStructLit(t);
        }
        next();
        auto e = makeExpr(ExprKind::Ident, t.pos);
        e->name = t.text;
        return e;
    }
    failAt("expected expression, found '" + t.text + "'");
}

ExprPtr Parser::parseArrayLit() {
    Pos p = peek().pos;
    auto lit = makeExpr(ExprKind::ArrayLit, p);
    expect("[");
    if (!at("]")) {
        for (;;) {
            lit->args.push_back(parseExpr());
            if (at(",")) {
                next();
                if (at("]")) break;  // trailing comma
                continue;
            }
            break;
        }
    }
    expect("]");
    return lit;
}

ExprPtr Parser::parseStructLit(const Token& nameToken) {
    auto lit = makeExpr(ExprKind::StructLit, nameToken.pos);
    lit->name = nameToken.text;
    expect("{");
    if (!at("}")) {
        for (;;) {
            if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected field name");
            std::string fieldName = next().text;
            expect(":");
            auto value = parseExpr();
            lit->fieldNames.push_back(fieldName);
            lit->args.push_back(std::move(value));
            if (at(",")) {
                next();
                if (at("}")) break;  // trailing comma
                continue;
            }
            break;
        }
    }
    expect("}");
    return lit;
}

std::string Parser::decodeStringPart(const std::string& raw) {
    std::string out;
    for (size_t i = 0; i < raw.size(); i++) {
        char c = raw[i];
        if (c == '\\' && i + 1 < raw.size()) {
            char nc = raw[i + 1];
            switch (nc) {
                case 'n': out.push_back('\n'); break;
                case 't': out.push_back('\t'); break;
                case 'r': out.push_back('\r'); break;
                case '0': out.push_back('\0'); break;
                case '\\': out.push_back('\\'); break;
                case '"': out.push_back('"'); break;
                case '\'': out.push_back('\''); break;
                default: out.push_back(nc); break;
            }
            i++;
            continue;
        }
        out.push_back(c);
    }
    return out;
}

ExprPtr Parser::parseStringToken(const Token& t) {
    auto lit = makeExpr(ExprKind::StringLit, t.pos);
    std::string raw = t.text;
    size_t i = 0, n = raw.size();
    std::string cur;
    auto flushText = [&]() {
        if (!cur.empty()) lit->strParts.push_back({decodeStringPart(cur), nullptr});
        cur.clear();
    };
    while (i < n) {
        if (raw[i] == '{' && i + 1 < n && raw[i + 1] == '{') {
            // literal {
            cur.push_back('{');
            i += 2;
            continue;
        }
        if (raw[i] == '{') {
            // interpolation hole
            size_t j = i + 1;
            int depth = 1;
            bool inStr = false;
            char strQuote = 0;
            while (j < n) {
                char c = raw[j];
                if (inStr) {
                    if (c == '\\') j++;
                    else if (c == strQuote) inStr = false;
                } else {
                    if (c == '"' || c == '\'') { inStr = true; strQuote = c; }
                    else if (c == '{') depth++;
                    else if (c == '}') { depth--; if (depth == 0) break; }
                }
                j++;
            }
            if (depth != 0) failAt("unterminated string interpolation");
            std::string inner = raw.substr(i + 1, j - i - 1);
            flushText();
            lit->strParts.push_back({"", parseStringHole(inner, t.pos)});
            i = j + 1;
            continue;
        }
        cur.push_back(raw[i++]);
    }
    flushText();
    if (lit->strParts.empty()) lit->strParts.push_back({"", nullptr});
    return lit;
}

ExprPtr Parser::parseStringHole(const std::string& inner, Pos parentPos) {
    auto trim = [](const std::string& s) {
        auto isSpace = [](char c) { return c == ' ' || c == '\t'; };
        size_t a = 0, b = s.size();
        while (a < b && isSpace(s[a])) a++;
        while (b > a && isSpace(s[b - 1])) b--;
        return s.substr(a, b - a);
    };
    std::string text = trim(inner);
    if (text.empty()) failAt("unexpected end of string interpolation");
    auto tokens = lex(text, "<interpolation>");
    Parser sub(tokens, "<interpolation>");
    try {
        auto e = sub.parseExpr();
        if (sub.peek().kind != TokKind::Eof)
            throw CompileError("unexpected '" + sub.peek().text + "' in interpolation", parentPos);
        return e;
    } catch (CompileError& err) {
        throw CompileError(err.what(), parentPos);
    }
}

} // namespace piskra
