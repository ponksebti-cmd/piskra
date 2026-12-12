#include "parser.h"
#include "util.h"

#include <cstdlib>
#include <map>

namespace piskra {

bool Parser::isKeyword(const std::string& text) {
    return text == "let" || text == "var" || text == "struct" || text == "def" || text == "function" ||
           text == "if" || text == "then" || text == "else" || text == "elseif" || text == "end" ||
           text == "while" || text == "for" || text == "do" || text == "in" ||
           text == "return" || text == "break" || text == "continue" ||
           text == "and" || text == "or" || text == "not";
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

static std::string dynamicExprType(const Expr& e, const std::map<std::string,std::string>& vars) {
    switch(e.kind){
        case ExprKind::IntLit:case ExprKind::FloatLit:return "number";
        case ExprKind::StringLit:return "string";
        case ExprKind::BoolLit:return "bool";
        case ExprKind::NilLit:return "nil";
        case ExprKind::ArrayLit:return "list";
        case ExprKind::MapLit:case ExprKind::StructLit:return "map";
        case ExprKind::FunctionLit:return "function";
        case ExprKind::Ident:{auto i=vars.find(e.name);return i==vars.end()?"":i->second;}
        case ExprKind::Paren:return dynamicExprType(*e.a,vars);
        case ExprKind::Unary:return e.op=="!"?"bool":dynamicExprType(*e.a,vars);
        case ExprKind::Binary:
            if(e.op=="=="||e.op=="!="||e.op=="<"||e.op==">"||e.op=="<="||e.op==">="||e.op=="&&"||e.op=="||")return "bool";
            if(e.op=="+") {auto a=dynamicExprType(*e.a,vars),b=dynamicExprType(*e.b,vars);if(a=="string"||b=="string")return "string";}
            return "number";
        default:return "";
    }
}
static bool hasDynamicExpr(const Expr& e) {
    if(e.kind==ExprKind::MapLit||e.kind==ExprKind::FunctionLit||e.kind==ExprKind::NilLit)return true;
    if(e.kind==ExprKind::ArrayLit&&!e.args.empty()){
        std::string first=dynamicExprType(*e.args.front(),{});
        for(size_t i=1;i<e.args.size();++i){std::string next=dynamicExprType(*e.args[i],{});if(!first.empty()&&!next.empty()&&first!=next)return true;}
    }
    if(e.a&&hasDynamicExpr(*e.a))return true;
    if(e.b&&hasDynamicExpr(*e.b))return true;
    for(const auto& a:e.args)if(a&&hasDynamicExpr(*a))return true;
    for(const auto& p:e.strParts)if(p.expr&&hasDynamicExpr(*p.expr))return true;
    return false;
}
static void detectDynamicAssignments(const std::vector<StmtPtr>& stmts,std::map<std::string,std::string> vars,bool& dynamic){
    for(const auto& s:stmts){
        if(s->expr&&hasDynamicExpr(*s->expr))dynamic=true;
        if(s->expr2&&hasDynamicExpr(*s->expr2))dynamic=true;
        if(s->kind==StmtKind::Let||s->kind==StmtKind::Var)vars[s->name]=dynamicExprType(*s->expr,vars);
        else if((s->kind==StmtKind::Assign||s->kind==StmtKind::CompoundAssign)&&s->target&&s->target->kind==ExprKind::Ident){
            const std::string& n=s->target->name;std::string t=dynamicExprType(*s->expr,vars);
            if(n=="print"||n=="puts"||n=="len"||n=="int"||n=="float"||n=="str")dynamic=true;
            auto i=vars.find(n);if(i!=vars.end()&&((!t.empty()&&i->second!=t)||t.empty()))dynamic=true;
            if(!t.empty())vars[n]=t;
        }
        detectDynamicAssignments(s->body,vars,dynamic);detectDynamicAssignments(s->elseBody,vars,dynamic);
    }
}

// ---------- program ----------
Program Parser::parseProgram() {
    Program prog;
    prog.file = file_;
    std::vector<StmtPtr> scriptBody;
    Pos scriptPos;
    while (peek().kind != TokKind::Eof) {
        const std::string& text = peek().text;
        if (text == "struct") prog.structs.push_back(parseStructDef());
        else if (text == "def" || text == "function") {
            if (text == "function") dynamicSyntax_ = true;
            prog.funcs.push_back(parseFuncDef());
        } else {
            auto stmt = parseStmt();
            if (scriptBody.empty()) scriptPos = stmt->pos;
            scriptBody.push_back(std::move(stmt));
        }
    }
    bool hasMain = false;
    for (const auto& fn : prog.funcs) hasMain |= fn.name == "main";
    if (!scriptBody.empty()) {
        prog.scriptMode = true;
        dynamicSyntax_ = true;
        if (hasMain) throw CompileError("top-level script statements cannot be combined with an explicit main()", scriptPos);
        FuncDef script; script.name = "main"; script.pos = scriptPos; script.body = std::move(scriptBody);
        prog.funcs.push_back(std::move(script));
    } else if (!hasMain) {
        FuncDef entry; entry.name = "main"; entry.pos = peek().pos; prog.funcs.push_back(std::move(entry));
    }
    for(const auto& fn:prog.funcs){std::map<std::string,std::string> vars;for(const auto& p:fn.params)vars[p.name]=p.typeAnn.empty()?"param":p.typeAnn;detectDynamicAssignments(fn.body,vars,dynamicSyntax_);}
    prog.dynamicMode = dynamicSyntax_;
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
    if (at("{")) fd.body = parseBlock();
    else { fd.body = parseUntil({"end"}); expect("end"); }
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

std::vector<StmtPtr> Parser::parseUntil(const std::vector<std::string>& stops) {
    std::vector<StmtPtr> stmts;
    auto stop = [&]() { for (const auto& x : stops) if (at(x)) return true; return false; };
    while (!stop()) {
        if (peek().kind == TokKind::Eof) failAt("unterminated block: expected '" + stops.front() + "'");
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
        if ((kw == "print" || kw == "puts") && peekN(1).text != "(" && peekN(1).text != "=" &&
            peekN(1).text != "+=" && peekN(1).text != "-=" && peekN(1).text != "*=" && peekN(1).text != "/=") {
            next(); auto call = makeExpr(ExprKind::Call, t.pos); call->name = kw;
            auto callee = makeExpr(ExprKind::Ident, t.pos); callee->name = kw; call->a = std::move(callee);
            if (!at("end") && !at("else") && !at("}") && peek().kind != TokKind::Eof) {
                call->args.push_back(parseExpr()); while (eat(",")) call->args.push_back(parseExpr());
            }
            auto stmt = std::make_unique<Stmt>(StmtKind::ExprStmt, t.pos); stmt->expr = std::move(call);
            dynamicSyntax_ = true; return stmt;
        }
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
    noStructLit_ = true; stmt->expr = parseExpr(); noStructLit_ = false;
    if (!eat("then")) {
        stmt->body = parseBlock();
        if (eat("else")) { if (eat("if")) stmt->elseBody.push_back(parseIfStmt(peek().pos)); else stmt->elseBody=parseBlock(); }
        return stmt;
    }
    dynamicSyntax_ = true;
    Stmt* branch=stmt.get();
    for (;;) {
        branch->body=parseUntil({"elseif","else","end"});
        if(eat("elseif")){
            auto nested=std::make_unique<Stmt>(StmtKind::If,peek().pos);
            noStructLit_=true;nested->expr=parseExpr();noStructLit_=false;expect("then");
            branch->elseBody.push_back(std::move(nested));branch=branch->elseBody.back().get();continue;
        }
        if(eat("else")){
            if(eat("if")){
                auto nested=std::make_unique<Stmt>(StmtKind::If,peek().pos);
                noStructLit_=true;nested->expr=parseExpr();noStructLit_=false;expect("then");
                branch->elseBody.push_back(std::move(nested));branch=branch->elseBody.back().get();continue;
            }
            branch->elseBody=parseUntil({"end"});
        }
        expect("end");return stmt;
    }
}

StmtPtr Parser::parseWhileStmt(Pos pos) {
    auto stmt=std::make_unique<Stmt>(StmtKind::While,pos);
    noStructLit_=true;stmt->expr=parseExpr();noStructLit_=false;
    if(eat("do")){dynamicSyntax_=true;stmt->body=parseUntil({"end"});expect("end");}
    else stmt->body=parseBlock();
    return stmt;
}

StmtPtr Parser::parseForStmt(Pos pos) {
    auto stmt=std::make_unique<Stmt>(StmtKind::For,pos);
    if(peek().kind!=TokKind::Ident||isKeyword(peek().text))failAt("expected loop variable");
    stmt->name=next().text;
    if(eat("=")){
        stmt->numericFor=true;stmt->expr=parseExpr();expect(",");stmt->expr2=parseExpr();
        if(!eat("do")) failAt("expected 'do' after numeric for range");
        dynamicSyntax_=true;
    }else{
        if(eat(",")){if(peek().kind!=TokKind::Ident||isKeyword(peek().text))failAt("expected second loop variable");stmt->name2=next().text;}
        if(!eat("in"))failAt("expected 'in' or '=' after loop variable");
        noStructLit_=true;stmt->expr2=parseExpr();noStructLit_=false;
        if(!eat("do")){
            if(at("{")){stmt->body=parseBlock();return stmt;}
            dynamicSyntax_=true;stmt->body=parseUntil({"end"});expect("end");return stmt;
        }
        dynamicSyntax_=true;
    }
    stmt->body=parseUntil({"end"});expect("end");return stmt;
}

StmtPtr Parser::parseReturnStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::Return, pos);
    if (at("}") || at("end") || at("else") || at("elseif") || peek().kind == TokKind::Eof) {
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
    while (at("||") || at("or")) {
        next();
        auto rhs = parseAnd();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary("||", std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseAnd() {
    ExprPtr lhs = parseEquality();
    while (at("&&") || at("and")) {
        next();
        auto rhs = parseEquality();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary("&&", std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseEquality() {
    ExprPtr lhs = parseRelational();
    for (;;) {
        if (at("==") || at("!=")) {
            std::string op = next().text;
            auto rhs = parseRelational();
            Pos lhsPos = lhs->pos;
            lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhsPos);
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
            Pos lhsPos = lhs->pos;
            lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhsPos);
        } else break;
    }
    return lhs;
}

ExprPtr Parser::parseShift() {
    ExprPtr lhs = parseBitAnd();
    while (at("<<") || at(">>")) {
        std::string op = next().text;
        auto rhs = parseBitAnd();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseBitAnd() {
    ExprPtr lhs = parseBitXor();
    while (at("&")) {
        next();
        auto rhs = parseBitXor();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary("&", std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseBitXor() {
    ExprPtr lhs = parseBitOr();
    while (at("^")) {
        next();
        auto rhs = parseBitOr();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary("^", std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseBitOr() {
    ExprPtr lhs = parseAdditive();
    while (at("|")) {
        next();
        auto rhs = parseAdditive();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary("|", std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseAdditive() {
    ExprPtr lhs = parseMultiplicative();
    while (at("+") || at("-")) {
        std::string op = next().text;
        auto rhs = parseMultiplicative();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseMultiplicative() {
    ExprPtr lhs = parseUnary();
    while (at("*") || at("/") || at("%")) {
        std::string op = next().text;
        auto rhs = parseUnary();
        Pos lhsPos = lhs->pos;
        lhs = makeBinary(op, std::move(lhs), std::move(rhs), lhsPos);
    }
    return lhs;
}

ExprPtr Parser::parseUnary() {
    if (at("!") || at("not") || at("-") || at("~")) {
        Token t = next(); auto operand=parseUnary();
        return makeUnary(t.text=="not"?"!":t.text,std::move(operand),t.pos);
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
        if (at("(")) {
            Pos callPos=peek().pos;next();auto call=makeExpr(ExprKind::Call,callPos);
            if(expr->kind==ExprKind::Ident)call->name=expr->name;else dynamicSyntax_=true;
            call->a=std::move(expr);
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
    if (t.kind == TokKind::Sym && t.text == "[") return parseArrayLit();
    if (t.kind == TokKind::Sym && t.text == "{") { dynamicSyntax_=true; return parseMapLit(); }
    if (t.kind == TokKind::Ident && t.text == "function") { dynamicSyntax_=true; return parseFunctionExpr(); }
    if (t.kind == TokKind::Ident) {
        if (t.text == "true") {
            next();
            auto e = makeExpr(ExprKind::BoolLit, t.pos);
            e->boolVal = true;
            return e;
        }
        if (t.text == "false") {
            next(); auto e=makeExpr(ExprKind::BoolLit,t.pos);e->boolVal=false;return e;
        }
        if(t.text=="nil"||t.text=="null"){next();return makeExpr(ExprKind::NilLit,t.pos);}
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

ExprPtr Parser::parseMapLit() {
    auto lit=makeExpr(ExprKind::MapLit,peek().pos);expect("{");
    if(!at("}"))for(;;){
        std::string key;
        if(peek().kind==TokKind::Ident&&!isKeyword(peek().text))key=next().text;
        else if(peek().kind==TokKind::Str){Token t=next();key=decodeStringPart(t.text);}
        else failAt("expected map key (name or string)");
        if(!eat("="))expect(":");
        lit->fieldNames.push_back(key);lit->args.push_back(parseExpr());
        if(eat(",")){if(at("}"))break;continue;}break;
    }
    expect("}");return lit;
}

ExprPtr Parser::parseFunctionExpr() {
    Token token=expect("function");auto fn=std::make_shared<FuncDef>();fn->name="__anonymous";fn->pos=token.pos;
    if(eat("(")){if(!at(")"))for(;;){fn->params.push_back(parseParam());if(eat(","))continue;break;}expect(")");}
    if(at("{"))fn->body=parseBlock();else{fn->body=parseUntil({"end"});expect("end");}
    auto e=makeExpr(ExprKind::FunctionLit,token.pos);e->function=std::move(fn);return e;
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
