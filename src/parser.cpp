#include "parser.h"
#include "util.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>

namespace piskra {

std::string hostPlatformName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

bool isKnownPlatformName(const std::string& name) {
    return name == "windows" || name == "linux" || name == "macos";
}

bool Parser::looksLikeImport() const {
    if (peek().text != "import") return false;
    const Token& n1 = peekN(1);
    if (n1.kind == TokKind::Str) return true;
    if (n1.text == "{") return true;
    if (n1.kind == TokKind::Ident && peekN(2).text == "from") return true;
    return false;
}

bool Parser::isExportStart() const {
    if (peek().text != "export") return false;
    const Token& n1 = peekN(1);
    if (n1.text == "function" || n1.text == "def" || n1.text == "const" ||
        n1.text == "async" || n1.text == "thread") return true;
    if (n1.text == "[") return true;
    if (n1.text == "{") return true; // re-export: export { a, b as c } from "..." 
    if (n1.kind == TokKind::Ident && (peekN(2).text == "=" || peekN(2).text == ":")) return true;
    return false;
}

StmtPtr Parser::parseImportStmt(Pos pos, bool reexport) {
    if (!reexport) next(); // 'import' (for a re-export the caller already consumed 'export')
    auto stmt = std::make_unique<Stmt>(StmtKind::Import, pos);
    stmt->reexport = reexport;
    auto readPath = [&]() {
        if (peek().kind != TokKind::Str) failAt("expected a module path string");
        Token t = next();
        ExprPtr lit = parseStringToken(t);
        std::string path;
        for (auto& part : lit->strParts) {
            if (part.expr) failAt(t, "module path must be a plain string literal");
            path += part.text;
        }
        return path;
    };
    auto readName = [&](const char* what) {
        if (peek().kind != TokKind::Ident || isKeyword(peek().text))
            failAt(std::string("expected ") + what);
        return next().text;
    };
    if (reexport && !at("{"))
        failAt("expected '{' after 'export': re-export form is `export { name } from \"module\"`");
    if (!reexport && peek().kind == TokKind::Str) {
        stmt->modPath = readPath();
    } else if (at("{")) {
        next();
        if (!at("}")) {
            for (;;) {
                std::string orig = readName("an imported name");
                std::string alias = orig;
                if (at("as")) { next(); alias = readName("a name after 'as'"); }
                stmt->modNames.push_back({orig, alias});
                if (eat(",")) { if (at("}")) break; continue; }
                break;
            }
        }
        expect("}");
        expect("from");
        stmt->modPath = readPath();
    } else {
        stmt->modLocal = readName("a module name");
        expect("from");
        stmt->modPath = readPath();
    }
    return stmt;
}

bool Parser::isKeyword(const std::string& text) {
    return text == "struct" || text == "const" || text == "def" || text == "function" ||
           text == "if" || text == "then" || text == "else" || text == "elseif" || text == "end" ||
           text == "while" || text == "for" || text == "do" || text == "in" ||
           text == "return" || text == "break" || text == "continue" ||
           text == "and" || text == "or" || text == "not" ||
           text == "spawn" || text == "parallel" || text == "await";
}

static const char* structRemovedMsg =
    "'struct' has been removed; use a map literal instead, e.g. p = {x: 1, y: 2} (declare it `const` for an immutable value)";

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

// At the start of a top-level declaration, a run of plain identifiers
// immediately followed by a declaration keyword is a platform tag list
// (`windows function f() { ... }`, `linux macos const X = ...`). Anything
// else is left alone so ordinary statements (including calls of functions
// named like platforms) parse exactly as before.
bool Parser::scanPlatformTags(std::vector<std::string>& tags, Pos& firstPos) {
    // Collect plain identifiers up to the first token that can start (or
    // modify) a declaration. `async`/`thread`/`export` are contextual
    // starters, never tag candidates, so untagged declarations such as
    // `async function f()` are not mistaken for tagged ones.
    size_t i = pos_;
    std::vector<const Token*> idents;
    while (i < tokens_.size() && tokens_[i].kind == TokKind::Ident) {
        const std::string& t = tokens_[i].text;
        if (t == "async" || t == "thread" || t == "export" || t == "local" || isKeyword(t)) break;
        idents.push_back(&tokens_[i]);
        i++;
    }
    if (idents.empty()) return false;
    const std::string after = i < tokens_.size() ? tokens_[i].text : "";
    bool starter = after == "function" || after == "def" || after == "const" || after == "export" || after == "local" ||
                   ((after == "async" || after == "thread") && i + 1 < tokens_.size() &&
                    (tokens_[i + 1].text == "def" || tokens_[i + 1].text == "function" ||
                     tokens_[i + 1].text == "async" || tokens_[i + 1].text == "thread"));
    size_t tagCount = 0;
    if (starter) {
        tagCount = idents.size();
    } else if (idents.size() >= 2 && (after == "=" || after == ":")) {
        // Tagged plain assignment: `windows name = value` — every identifier
        // but the last is a tag; the last is the declared name.
        tagCount = idents.size() - 1;
    } else if (after == "[") {
        // Tagged destructure: `windows [a, b] = pair`. Require a comma inside
        // the brackets so an indexed assignment like `x[a] = 5` is untouched.
        size_t j = i + 1;
        bool comma = false;
        while (j < tokens_.size() && tokens_[j].kind != TokKind::Eof && tokens_[j].text != "]") {
            if (tokens_[j].text == ",") comma = true;
            j++;
        }
        if (comma && j + 1 < tokens_.size() && tokens_[j].text == "]" && tokens_[j + 1].text == "=")
            tagCount = idents.size();
    }
    if (tagCount == 0) return false;
    tags.clear();
    for (size_t k = 0; k < tagCount; k++) {
        const Token* t = idents[k];
        if (!isKnownPlatformName(t->text))
            throw CompileError(t->pos.str() + ": unknown platform '" + t->text +
                               "' (expected one of: linux, macos, windows)", t->pos);
        tags.push_back(t->text);
    }
    firstPos = idents.front()->pos;
    pos_ += tagCount;
    return true;
}

// Compile-time platform selection over top-level declarations, run before
// semantic analysis and code generation so dropped declarations never reach
// the checker, QBE, or the linker. Functions and `const` declarations are
// grouped by name: a single tagged match wins over the untagged default
// (and drops it); no match falls back to a lone untagged default. Plain
// tagged assignments/destructures are platform-guarded statements: kept
// iff the target platform is among their tags. Groups with no tagged
// members are left untouched (the checker reports duplicates as before).
void Parser::applyPlatformSelection(Program& prog, std::vector<StmtPtr>& scriptBody) {
    auto matches = [&](const std::vector<std::string>& tags) {
        return std::find(tags.begin(), tags.end(), targetPlatform_) != tags.end();
    };
    auto resolveGroup = [&](const std::string& name, const char* kind,
                            const std::vector<std::vector<std::string>>& plats,
                            const std::vector<Pos>& poss) {
        std::set<size_t> drop;
        bool anyTagged = false;
        std::vector<size_t> matchIdx, untaggedIdx;
        std::vector<std::string> allTags;
        for (size_t i = 0; i < plats.size(); i++) {
            if (plats[i].empty()) { untaggedIdx.push_back(i); continue; }
            anyTagged = true;
            for (const auto& t : plats[i])
                if (std::find(allTags.begin(), allTags.end(), t) == allTags.end()) allTags.push_back(t);
            if (matches(plats[i])) matchIdx.push_back(i);
        }
        if (!anyTagged) return drop;
        if (matchIdx.size() > 1) {
            const Pos& pp = poss[matchIdx[1]];
            throw CompileError(pp.str() + ": ambiguous declaration of '" + name + "' for platform '" +
                               targetPlatform_ + "': " + std::to_string(matchIdx.size()) + " " + kind +
                               " declarations match", pp);
        }
        if (matchIdx.size() == 1) {
            for (size_t i = 0; i < plats.size(); i++)
                if (i != matchIdx[0]) drop.insert(i);
            return drop;
        }
        if (untaggedIdx.size() == 1) {
            for (size_t i = 0; i < plats.size(); i++)
                if (i != untaggedIdx[0]) drop.insert(i);
            return drop;
        }
        if (untaggedIdx.size() > 1) {
            const Pos& pp = poss[untaggedIdx[1]];
            throw CompileError(pp.str() + ": ambiguous declaration of '" + name + "' for platform '" +
                               targetPlatform_ + "': multiple untagged " + kind + " declarations", pp);
        }
        std::string declaredFor;
        for (size_t i = 0; i < allTags.size(); i++) {
            if (i) declaredFor += ", ";
            declaredFor += allTags[i];
        }
        const Pos& pp = poss.front();
        throw CompileError(pp.str() + ": no declaration of '" + name + "' for platform '" + targetPlatform_ +
                           "' (declared only for: " + declaredFor + ")", pp);
    };

    {   // functions (function/def, async/thread, export, extension methods)
        std::map<std::string, std::vector<size_t>> groups;
        for (size_t i = 0; i < prog.funcs.size(); i++) {
            const FuncDef& fn = prog.funcs[i];
            groups[(fn.extension ? "." : "") + fn.name].push_back(i);
        }
        std::set<size_t> drop;
        for (auto& kv : groups) {
            std::vector<std::vector<std::string>> plats;
            std::vector<Pos> poss;
            for (size_t i : kv.second) {
                plats.push_back(prog.funcs[i].platforms);
                poss.push_back(prog.funcs[i].pos);
            }
            for (size_t local : resolveGroup(prog.funcs[kv.second[0]].name, "function", plats, poss))
                drop.insert(kv.second[local]);
        }
        if (!drop.empty()) {
            std::vector<FuncDef> kept;
            for (size_t i = 0; i < prog.funcs.size(); i++)
                if (!drop.count(i)) kept.push_back(std::move(prog.funcs[i]));
            prog.funcs = std::move(kept);
        }
    }
    {   // top-level const declarations + platform-guarded plain declarations
        auto constKey = [](const Stmt& s) {
            if (s.kind == StmtKind::Destructure) {
                std::string k;
                for (size_t i = 0; i < s.names.size(); i++) {
                    if (i) k += ",";
                    k += s.names[i];
                }
                return k;
            }
            return (s.target && s.target->kind == ExprKind::Ident) ? s.target->name : std::string();
        };
        std::map<std::string, std::vector<size_t>> groups;
        for (size_t i = 0; i < scriptBody.size(); i++)
            if (scriptBody[i]->isConst) groups[constKey(*scriptBody[i])].push_back(i);
        std::set<size_t> drop;
        for (auto& kv : groups) {
            std::vector<std::vector<std::string>> plats;
            std::vector<Pos> poss;
            for (size_t i : kv.second) {
                plats.push_back(scriptBody[i]->platforms);
                poss.push_back(scriptBody[i]->pos);
            }
            for (size_t local : resolveGroup(kv.first, "const", plats, poss))
                drop.insert(kv.second[local]);
        }
        for (size_t i = 0; i < scriptBody.size(); i++) {
            Stmt& s = *scriptBody[i];
            if (s.isConst || s.platforms.empty()) continue;
            if (!matches(s.platforms)) drop.insert(i);
        }
        if (!drop.empty()) {
            std::vector<StmtPtr> kept;
            for (size_t i = 0; i < scriptBody.size(); i++)
                if (!drop.count(i)) kept.push_back(std::move(scriptBody[i]));
            scriptBody = std::move(kept);
        }
    }
}

Program Parser::parseProgram() {
    Program prog;
    prog.file = file_;
    std::vector<StmtPtr> scriptBody;
    Pos scriptPos;
    while (peek().kind != TokKind::Eof) {
        std::vector<std::string> tags;
        Pos tagPos;
        bool hadTags = scanPlatformTags(tags, tagPos);
        const std::string& text = peek().text;
        if (text == "struct") failAt(peek(), structRemovedMsg);
        else if (text == "def" || text == "function") {
            FuncDef fn = parseFuncDef();
            fn.platforms = tags;
            prog.funcs.push_back(std::move(fn));
        } else if ((text == "async" || text == "thread") &&
                   (peekN(1).text == "def" || peekN(1).text == "function" ||
                    peekN(1).text == "async" || peekN(1).text == "thread")) {
            Token mod = next();
            bool isAsyncMod = mod.text == "async";
            if (peek().text == "async" || peek().text == "thread")
                failAt(mod, "a function cannot be both 'async' and 'thread'");
            FuncDef fn = parseFuncDef();
            if (isAsyncMod) fn.isAsync = true; else fn.isThread = true;
            fn.platforms = tags;
            prog.funcs.push_back(std::move(fn));
        } else if (text == "import" && looksLikeImport()) {
            auto stmt = parseImportStmt(peek().pos);
            if (scriptBody.empty()) scriptPos = stmt->pos;
            scriptBody.push_back(std::move(stmt));
        } else if (text == "export" && isExportStart()) {
            Token expTok = next();
            const std::string& head = peek().text;
            if (head == "{") {
                auto stmt = parseImportStmt(expTok.pos, true);
                stmt->platforms = tags;
                if (scriptBody.empty()) scriptPos = stmt->pos;
                scriptBody.push_back(std::move(stmt));
            } else if (head == "function" || head == "def") {
                FuncDef fn = parseFuncDef();
                if (fn.extension) failAt(expTok, "extension methods cannot be exported");
                fn.isExport = true;
                fn.platforms = tags;
                prog.funcs.push_back(std::move(fn));
            } else if ((head == "async" || head == "thread") &&
                       (peekN(1).text == "def" || peekN(1).text == "function" ||
                        peekN(1).text == "async" || peekN(1).text == "thread")) {
                Token mod = next();
                bool isAsyncMod = mod.text == "async";
                if (peek().text == "async" || peek().text == "thread")
                    failAt(mod, "a function cannot be both 'async' and 'thread'");
                FuncDef fn = parseFuncDef();
                if (fn.extension) failAt(expTok, "extension methods cannot be exported");
                if (isAsyncMod) fn.isAsync = true; else fn.isThread = true;
                fn.isExport = true;
                fn.platforms = tags;
                prog.funcs.push_back(std::move(fn));
            } else {
                auto stmt = parseStmt();
                bool ok = (stmt->kind == StmtKind::Assign && stmt->target &&
                           stmt->target->kind == ExprKind::Ident) ||
                          stmt->kind == StmtKind::Destructure;
                if (!ok) failAt(expTok, "'export' must precede a declaration (function, const, or assignment)");
                stmt->isExport = true;
                stmt->platforms = tags;
                if (scriptBody.empty()) scriptPos = stmt->pos;
                scriptBody.push_back(std::move(stmt));
            }
        } else {
            auto stmt = parseStmt();
            if (hadTags) {
                bool decl = stmt->kind == StmtKind::Destructure ||
                            (stmt->kind == StmtKind::Assign && stmt->target &&
                             stmt->target->kind == ExprKind::Ident);
                if (!decl)
                    throw CompileError(tagPos.str() +
                        ": platform tags must precede a declaration (function, const, or assignment)", tagPos);
                stmt->platforms = tags;
            }
            if (scriptBody.empty()) scriptPos = stmt->pos;
            scriptBody.push_back(std::move(stmt));
        }
    }
    applyPlatformSelection(prog, scriptBody);
    bool hasMain = false;
    for (const auto& fn : prog.funcs) hasMain |= fn.name == "main";
    if (!scriptBody.empty()) {
        prog.scriptMode = true;
        if (hasMain) throw CompileError("top-level script statements cannot be combined with an explicit main()", scriptPos);
        FuncDef script; script.name = "main"; script.pos = scriptPos; script.body = std::move(scriptBody);
        prog.funcs.push_back(std::move(script));
    } else if (!hasMain) {
        FuncDef entry; entry.name = "main"; entry.pos = peek().pos; prog.funcs.push_back(std::move(entry));
    }
    return prog;
}

// ---------- functions ----------
FuncDef Parser::parseFuncDef() {
    Token kw = next();
    FuncDef fd;
    fd.pos = kw.pos;
    fd.extension = eat(".");
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected function name");
    fd.name = next().text;
    expect("(");
    if (!at(")")) {
        for (;;) {
            if (eat("...")) { fd.variadic = true; break; }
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
    if (fd.extension) {
        if (fd.params.empty()) failAt(kw, "extension methods require a receiver parameter");
        fd.params.front().byReference = true;
    }
    if (at(":")) {
        next();
        fd.returnTypeAnn = parseTypeSpec();
        fd.hasReturnTypeAnn = true;
    }
    fd.body = parseBlock();
    return fd;
}

Param Parser::parseParam() {
    Param p;
    p.pos = peek().pos;
    if (at("const")) { next(); p.isConst = true; p.pos = peek().pos; }
    if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected parameter name");
    p.name = next().text;
    if (at(":")) {
        next();
        p.typeAnn = parseTypeSpec();
        p.hasTypeAnn = true;
    }
    if (eat("=")) p.defaultExpr = parseExpr();
    return p;
}

// ---------- type annotations ----------
// Grammar:
//   Type    := Postfix ('|' Postfix)*
//   Postfix := Primary ('?' | '[]')*
//   Primary := '(' Type ')' | 'function' '(' [Type (',' Type)* [', ...']] ')' [':' Type]
//            | ('List'|'Array') '<' Type '>' | 'Map' '<' Type ',' Type '>'
//            | Name ['<' Type (',' Type)* '>']
// `Type?` normalizes to `Type|Nil`; `T[]` to `List<T>`. Names are
// canonicalized case-insensitively (int->Int, boolean->Bool, number->Number,
// string->String, ...); unknown names are rejected by the semantic checker.
static std::string lowerAscii(std::string text) {
    for (char& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

TypeSpec Parser::parseTypeSpec() {
    Pos start = peek().pos;
    std::vector<TypeSpec> parts;
    parts.push_back(parseTypePostfix());
    while (at("|")) {
        next();
        parts.push_back(parseTypePostfix());
    }
    if (parts.size() == 1) return std::move(parts.front());
    TypeSpec uni;
    uni.kind = TypeSpec::Kind::Union;
    uni.pos = start;
    for (auto& part : parts) {
        if (part.kind == TypeSpec::Kind::Union) {
            for (auto& sub : part.args) uni.args.push_back(std::move(sub));
        } else uni.args.push_back(std::move(part));
    }
    return uni;
}

TypeSpec Parser::parseTypePostfix() {
    TypeSpec type = parseTypePrimary();
    for (;;) {
        if (at("?")) {
            next();
            TypeSpec uni;
            uni.kind = TypeSpec::Kind::Union;
            uni.pos = type.pos;
            if (type.kind == TypeSpec::Kind::Union) uni.args = std::move(type.args);
            else uni.args.push_back(std::move(type));
            uni.args.push_back(TypeSpec::named("Nil", uni.pos));
            type = std::move(uni);
            continue;
        }
        if (at("[") && peekN(1).text == "]") {
            next(); next();
            TypeSpec list;
            list.kind = TypeSpec::Kind::List;
            list.pos = type.pos;
            list.args.push_back(std::move(type));
            type = std::move(list);
            continue;
        }
        break;
    }
    return type;
}

TypeSpec Parser::parseTypePrimary() {
    if (at("(")) {
        next();
        TypeSpec inner = parseTypeSpec();
        expect(")");
        return inner;
    }
    if (peek().kind != TokKind::Ident || peek().text == "in")
        failAt("expected a type name");
    Token nameTok = next();
    std::string lower = lowerAscii(nameTok.text);
    auto genericArgs = [&]() {
        std::vector<TypeSpec> args;
        expect("<");
        for (;;) {
            args.push_back(parseTypeSpec());
            if (!eat(",")) break;
        }
        expect(">");
        return args;
    };
    if (lower == "function" && at("(")) {
        next();
        TypeSpec fn;
        fn.kind = TypeSpec::Kind::Function;
        fn.pos = nameTok.pos;
        if (!at(")")) {
            for (;;) {
                if (eat("...")) { fn.variadic = true; break; }
                fn.args.push_back(parseTypeSpec());
                if (!eat(",")) break;
            }
        }
        expect(")");
        if (eat(":")) fn.returnType = std::make_shared<TypeSpec>(parseTypeSpec());
        return fn;
    }
    if ((lower == "list" || lower == "array") && at("<")) {
        TypeSpec t;
        t.kind = TypeSpec::Kind::List;
        t.pos = nameTok.pos;
        t.args = genericArgs();
        return t;
    }
    if (lower == "map" && at("<")) {
        TypeSpec t;
        t.kind = TypeSpec::Kind::Map;
        t.pos = nameTok.pos;
        t.args = genericArgs();
        return t;
    }
    TypeSpec t;
    t.pos = nameTok.pos;
    if (lower == "any") {
        t.kind = TypeSpec::Kind::Any;
    } else if (lower == "int" || lower == "integer") {
        t = TypeSpec::named("Int", nameTok.pos);
    } else if (lower == "float") {
        t = TypeSpec::named("Float", nameTok.pos);
    } else if (lower == "number") {
        t = TypeSpec::named("Number", nameTok.pos);
    } else if (lower == "string") {
        t = TypeSpec::named("String", nameTok.pos);
    } else if (lower == "bool" || lower == "boolean") {
        t = TypeSpec::named("Bool", nameTok.pos);
    } else if (lower == "nil" || lower == "void") {
        t = TypeSpec::named("Nil", nameTok.pos);
    } else if (lower == "task") {
        t = TypeSpec::named("Task", nameTok.pos);
    } else if (lower == "list" || lower == "array") {
        t.kind = TypeSpec::Kind::List;
    } else if (lower == "map") {
        t.kind = TypeSpec::Kind::Map;
    } else if (lower == "function") {
        t.kind = TypeSpec::Kind::Function;
        t.bareFunction = true;
    } else {
        t = TypeSpec::named(nameTok.text, nameTok.pos);
    }
    if (at("<")) t.args = genericArgs();
    return t;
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
    if (t.kind == TokKind::Ident && t.text == "local") { next(); return parseStmt(); }
    if (t.kind == TokKind::Ident) {
        const std::string& kw = t.text;
        if (kw == "let" || kw == "var") failAt(t, "declaration keywords 'let' and 'var' are not used; assign directly with 'name = value'");
        if (kw == "end" || kw == "then" || kw == "do" || kw == "elseif")
            failAt(t, "Lua-style block syntax is not supported; use brace-delimited blocks");
        if (kw == "struct") failAt(t, structRemovedMsg);
        if (kw == "export" && isExportStart()) failAt(t, "'export' declarations are only allowed at the top level of a module");
        if (kw == "import" && looksLikeImport()) failAt(t, "'import' is only allowed at the top level of a module");
        if (kw == "const") { next(); return parseConstStmt(t.pos); }
        if (kw == "try") { next(); return parseTryStmt(t.pos); }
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
            if (!at("}") && peek().kind != TokKind::Eof) {
                call->args.push_back(parseExpr()); while (eat(",")) call->args.push_back(parseExpr());
            }
            auto stmt = std::make_unique<Stmt>(StmtKind::ExprStmt, t.pos); stmt->expr = std::move(call);
            return stmt;
        }
    }
    if (at("[")) return parseDestructureStmt(t.pos);
    // optional binding annotation before assignment: `name: Type = value`
    if (t.kind == TokKind::Ident && peekN(1).text == ":") {
        size_t save = pos_;
        std::string name = next().text;
        next(); // ':'
        TypeSpec ann;
        bool ok = true;
        try { ann = parseTypeSpec(); } catch (CompileError&) { ok = false; pos_ = save; }
        if (ok && at("=")) {
            next();
            auto target = makeExpr(ExprKind::Ident, t.pos);
            target->name = name;
            auto stmt = parseAssign(std::move(target), "=", t.pos);
            stmt->typeAnn = std::move(ann);
            stmt->hasTypeAnn = true;
            return stmt;
        }
        pos_ = save;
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

/* const binding: `const name [: Type] = value` or `const [a, b] = expr`.
   A const binding may not be reassigned (checked semantically) and its
   value is deep-frozen at runtime, which lets the compiler fold reads of
   constant scalars and immutable container fields. */
StmtPtr Parser::parseConstStmt(Pos pos) {
    if (at("[")) return parseDestructureStmt(pos, true);
    if (peek().kind != TokKind::Ident || isKeyword(peek().text))
        failAt("expected a name after 'const' (or a destructuring pattern like 'const [a, b] = pair')");
    std::string name = next().text;
    TypeSpec ann;
    bool hasAnn = false;
    if (at(":")) {
        next();
        ann = parseTypeSpec();
        hasAnn = true;
    }
    if (!at("=")) failAt("const binding '" + name + "' requires an initializer ('const " + name + " = value')");
    next();
    auto target = makeExpr(ExprKind::Ident, pos);
    target->name = name;
    auto stmt = parseAssign(std::move(target), "=", pos);
    stmt->isConst = true;
    stmt->typeAnn = std::move(ann);
    stmt->hasTypeAnn = hasAnn;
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

StmtPtr Parser::parseDestructureStmt(Pos pos, bool isConst) {
    auto stmt = std::make_unique<Stmt>(StmtKind::Destructure, pos);
    stmt->isConst = isConst;
    expect("[");
    if (!at("]")) for (;;) {
        if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected name in destructuring pattern");
        stmt->names.push_back(next().text);
        if (!eat(",")) break;
    }
    expect("]");
    if (stmt->names.empty()) failAt("destructuring pattern cannot be empty");
    expect("=");
    stmt->expr = parseExpr();
    return stmt;
}

/* True when the tokens at `at` form `[name, name, ...] =`. A multi-name
   pattern can never be a valid index expression (indexes have no top-level
   commas), so it always ends the current postfix chain; a single-name
   pattern is ambiguous with `arr[name] = value` and only ends the chain
   when the '[' starts a new line (a fresh statement). This is what makes
   destructuring statements work after any preceding expression statement:
   `pair = [1, 2]` newline `[a, b] = pair` no longer parses the second '['
   as indexing into the array literal. */
bool Parser::looksLikeDestructure(size_t at, bool allowSingle, size_t& after) const {
    after = at;
    auto tok = [&](size_t i) -> const Token& {
        return tokens_[i < tokens_.size() ? i : tokens_.size() - 1];
    };
    if (tok(at).text != "[") return false;
    size_t i = at + 1;
    int names = 0;
    for (;;) {
        if (tok(i).kind != TokKind::Ident || isKeyword(tok(i).text)) return false;
        names++;
        i++;
        if (tok(i).text == ",") { i++; continue; }
        break;
    }
    if (names == 0 || tok(i).text != "]") return false;
    i++;
    if (tok(i).text != "=") return false;
    if (names < 2 && !allowSingle) return false;
    after = i;
    return true;
}

StmtPtr Parser::parseIfStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::If, pos);
    noStructLit_ = true;
    stmt->expr = parseExpr();
    noStructLit_ = false;
    stmt->body = parseBlock();
    if (eat("else")) {
        if (eat("if")) stmt->elseBody.push_back(parseIfStmt(peek().pos));
        else stmt->elseBody = parseBlock();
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
    if (eat("=")) {
        stmt->numericFor = true;
        noStructLit_ = true;
        stmt->expr = parseExpr();
        expect(",");
        stmt->expr2 = parseExpr();
        noStructLit_ = false;
    } else {
        if (eat(",")) {
            if (peek().kind != TokKind::Ident || isKeyword(peek().text)) failAt("expected second loop variable");
            stmt->name2 = next().text;
        }
        if (!eat("in")) failAt("expected 'in' or '=' after loop variable");
        noStructLit_ = true;
        stmt->expr2 = parseExpr();
        noStructLit_ = false;
    }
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

/* try { ... } catch name { ... } finally { ... }
   catch and finally are optional; at least one handler must be present. */
StmtPtr Parser::parseTryStmt(Pos pos) {
    auto stmt = std::make_unique<Stmt>(StmtKind::Try, pos);
    stmt->body = parseBlock();
    bool sawHandler = false;
    if (at("catch")) {
        next();
        if (peek().kind == TokKind::Ident && !isKeyword(peek().text) && peek().text != "catch" && peek().text != "finally" && peekN(1).text == "{") {
            stmt->catchName = next().text;
        }
        stmt->hasCatch = true;
        stmt->elseBody = parseBlock();
        sawHandler = true;
    }
    if (at("finally")) {
        next();
        stmt->hasFinally = true;
        stmt->finallyBody = parseBlock();
        sawHandler = true;
    }
    if (!sawHandler) failAt("try requires a catch or finally block");
    return stmt;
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
        if (at("<") || at("<=") || at(">") || at(">=") || at("in")) {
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
    while (at("+") || at("-") || at("..")) {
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
    if (startsArrowFunction()) return parseArrowFunction();
    if (at("!") || at("not") || at("-") || at("~") || at("spawn") || at("parallel") || at("await")) {
        Token t = next(); auto operand=parseUnary();
        if (t.text == "spawn" || t.text == "parallel" || t.text == "await") {
                if ((t.text == "spawn" || t.text == "parallel") && operand->kind != ExprKind::Call)
                failAt(t, "'" + t.text + "' expects a function call");
        }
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
            if(expr->kind==ExprKind::Ident)call->name=expr->name;else call->a=std::move(expr);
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
            size_t after = pos_;
            if (looksLikeDestructure(pos_, false, after)) break;
            if (pos_ > 0 && tokens_[pos_].pos.line != tokens_[pos_ - 1].pos.line &&
                looksLikeDestructure(pos_, true, after)) break;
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
    if (at("...")) { next();auto e=makeExpr(ExprKind::Ident,t.pos);e->name="...";return e; }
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
    if (t.kind == TokKind::Sym && t.text == "{") { return parseMapLit(); }
    if (t.kind == TokKind::Ident && (t.text == "async" || t.text == "thread")) {
        const std::string otherMod = t.text == "async" ? "thread" : "async";
        if (peekN(1).text == otherMod)
            failAt(t, "a function cannot be both 'async' and 'thread'");
        if (peekN(1).text == "function") {
            bool isAsyncMod = t.text == "async";
            next();
            auto e = parseFunctionExpr();
            if (e->function) {
                if (isAsyncMod) e->function->isAsync = true; else e->function->isThread = true;
            }
            return e;
        }
    }
    if (t.kind == TokKind::Ident && t.text == "function") { return parseFunctionExpr(); }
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
        // Struct literals were removed: `Name { ... }` is a migration error
        // with a pointer to map literals (in control-flow headers the '{'
        // opens the body block, so it is not an error there).
        if (!noStructLit_ && peekN(1).text == "{") {
            failAt(t, "struct literals have been removed; use a map literal instead, e.g. {x: 1, y: 2} (declare it `const` for an immutable value)");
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
        lit->args.push_back(parseExpr());
        if (at("for")) {
            lit->kind = ExprKind::ListComp;
            lit->a = std::move(lit->args.front());
            lit->args.clear();
                parseComprehensionClauses(*lit);
            expect("]");
            return lit;
        }
        while (eat(",")) {
            if (at("]")) break;  // trailing comma
            lit->args.push_back(parseExpr());
        }
    }
    expect("]");
    return lit;
}

void Parser::parseComprehensionClauses(Expr& expr) {
    while (eat("for")) {
        ComprehensionClause clause;
        if (peek().kind != TokKind::Ident || isKeyword(peek().text))
            failAt("expected comprehension target after 'for'");
        clause.targets.push_back(next().text);
        while (eat(",")) {
            if (peek().kind != TokKind::Ident || isKeyword(peek().text))
                failAt("expected name in comprehension target");
            clause.targets.push_back(next().text);
        }
        expect("in");
        clause.iterable = parseExpr();
        while (eat("if")) clause.filters.push_back(parseExpr());
        expr.comprehension.push_back(std::move(clause));
    }
    if (expr.comprehension.empty()) failAt("comprehension requires at least one 'for' clause");
}

ExprPtr Parser::parseMapLit() {
    Pos start=peek().pos;
    expect("{");
    if(!at("}")) {
        size_t saved=pos_;
        ExprPtr keyExpr=parseExpr();
        if(eat(":")) {
            ExprPtr valueExpr=parseExpr();
            if(at("for")) {
                auto comp=makeExpr(ExprKind::DictComp,start);
                comp->a=std::move(keyExpr);comp->b=std::move(valueExpr);
                parseComprehensionClauses(*comp);expect("}");return comp;
            }
        }
        pos_=saved;
    }
    auto lit=makeExpr(ExprKind::MapLit,start);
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
    if(eat("(")){if(!at(")"))for(;;){if(eat("...")){fn->variadic=true;break;}fn->params.push_back(parseParam());if(eat(","))continue;break;}expect(")");}
    if(at(":")){next();fn->returnTypeAnn=parseTypeSpec();fn->hasReturnTypeAnn=true;}
    fn->body = parseBlock();
    auto e=makeExpr(ExprKind::FunctionLit,token.pos);e->function=std::move(fn);return e;
}

bool Parser::startsArrowFunction() const {
    if (peek().kind == TokKind::Ident && peekN(1).text == "=>") return true;
    if (at("const") && peekN(1).kind == TokKind::Ident && peekN(2).text == "=>") return true;
    if (peek().kind == TokKind::Ident && peekN(1).text == ":" && peekN(2).kind == TokKind::Ident && peekN(3).text == "=>") return true;
    if (!at("(")) return false;
    size_t i = pos_ + 1;
    int depth = 1;
    while (i < tokens_.size() && depth > 0) {
        if (tokens_[i].text == "(") ++depth;
        else if (tokens_[i].text == ")") --depth;
        ++i;
    }
    if (depth != 0 || i >= tokens_.size()) return false;
    if (tokens_[i].text == "=>") return true;
    if (tokens_[i].text != ":") return false;
    // A return annotation is already parsed by parseArrowFunction. Scan its
    // balanced type grammar without consuming input: a map literal (e.g.
    // `(x): value`) must not be mistaken for an arrow.
    ++i;
    int angles = 0, parens = 0, brackets = 0;
    bool typeSeen = false;
    while (i < tokens_.size()) {
        const Token& t = tokens_[i];
        if (t.text == "=>" && angles == 0 && parens == 0 && brackets == 0) return typeSeen;
        if (t.kind == TokKind::Ident) { typeSeen = true; ++i; continue; }
        if (t.text == "<") ++angles;
        else if (t.text == ">") { if (angles == 0) return false; --angles; }
        else if (t.text == "(") ++parens;
        else if (t.text == ")") { if (parens == 0) return false; --parens; }
        else if (t.text == "[") ++brackets;
        else if (t.text == "]") { if (brackets == 0) return false; --brackets; }
        else if (t.text != "|" && t.text != "?" && t.text != "," && t.text != ":" && t.text != "...") return false;
        ++i;
    }
    return false;
}

ExprPtr Parser::parseArrowFunction() {
    Pos start=peek().pos;auto fn=std::make_shared<FuncDef>();fn->name="__arrow";fn->pos=start;
    if (at("const")) { auto cp=parseParam(); fn->params.push_back(cp); }
    else if (peek().kind==TokKind::Ident && peekN(1).text=="=>") { Param p;p.pos=peek().pos;p.name=next().text;fn->params.push_back(p); }
    else if (peek().kind==TokKind::Ident && peekN(1).text==":") { fn->params.push_back(parseParam()); }
    else {
        expect("(");
        if(!at(")"))for(;;){fn->params.push_back(parseParam());if(!eat(","))break;}
        expect(")");
    }
    if(at(":")){next();fn->returnTypeAnn=parseTypeSpec();fn->hasReturnTypeAnn=true;}
    expect("=>");
    if(at("{"))fn->body=parseBlock();
    else {auto ret=std::make_unique<Stmt>(StmtKind::Return,peek().pos);ret->expr=parseExpr();fn->body.push_back(std::move(ret));}
    auto e=makeExpr(ExprKind::FunctionLit,start);e->function=std::move(fn);return e;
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
