#pragma once

#include <memory>
#include <string>
#include <vector>

namespace piskra {

// ---------- positions & errors ----------
struct Pos {
    int line = 1, col = 1;
    std::string file = "<input>";
    std::string str() const { return file + ":" + std::to_string(line) + ":" + std::to_string(col); }
};

// ---------- type annotations ----------
// A parsed annotation. `Named` carries a canonical name (Int, Float, Number,
// String, Bool, Nil, Task, ...); List/Map/Function carry sub-types in `args`
// (Function: parameter types, with `returnType` separate). `Type?` is
// normalized to a union with Nil by the parser. `Any` is the unknown/
// unconstrained type used for unannotated positions.
struct TypeSpec {
    enum class Kind { Any, Named, List, Map, Function, Union } kind = Kind::Any;
    std::string name;                 // Named
    std::vector<TypeSpec> args;       // List: [elem]; Map: [key, value]; Function: params; Named: generic args (rejected by checker)
    std::shared_ptr<TypeSpec> returnType; // Function only
    bool variadic = false;            // Function only: `function(T, ...): R`
    bool bareFunction = false;        // Function only: plain `Function` with no signature
    Pos pos;

    static TypeSpec any() { return TypeSpec(); }
    static TypeSpec named(const std::string& n, Pos p = Pos()) {
        TypeSpec t; t.kind = Kind::Named; t.name = n; t.pos = p; return t;
    }
    static TypeSpec listOf(TypeSpec elem) {
        TypeSpec t; t.kind = Kind::List; t.args.push_back(std::move(elem)); return t;
    }
    static TypeSpec mapOf(TypeSpec key, TypeSpec value) {
        TypeSpec t; t.kind = Kind::Map;
        t.args.push_back(std::move(key)); t.args.push_back(std::move(value)); return t;
    }
    bool isAny() const { return kind == Kind::Any; }
    bool isNamed(const char* n) const { return kind == Kind::Named && name == n; }
    std::string str() const {
        switch (kind) {
            case Kind::Any: return "Any";
            case Kind::Named: {
                std::string out = name;
                if (!args.empty()) {
                    out += "<";
                    for (size_t i = 0; i < args.size(); ++i) {
                        if (i) out += ", ";
                        out += args[i].str();
                    }
                    out += ">";
                }
                return out;
            }
            case Kind::List:
                return args.empty() ? "List" : "List<" + args[0].str() + ">";
            case Kind::Map:
                return args.empty() ? "Map" : "Map<" + args[0].str() + ", " + args[1].str() + ">";
            case Kind::Function: {
                if (bareFunction) return "Function";
                std::string out = "function(";
                for (size_t i = 0; i < args.size(); ++i) {
                    if (i) out += ", ";
                    out += args[i].str();
                }
                if (variadic) { if (!args.empty()) out += ", "; out += "..."; }
                out += ")";
                if (returnType) out += ": " + returnType->str();
                return out;
            }
            case Kind::Union: {
                std::string out;
                for (size_t i = 0; i < args.size(); ++i) {
                    if (i) out += "|";
                    out += args[i].str();
                }
                return out;
            }
        }
        return "Any";
    }
};

// ---------- expressions ----------
struct Expr;
struct FuncDef;
using ExprPtr = std::unique_ptr<Expr>;
struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;

enum class ExprKind {
    IntLit, FloatLit, StringLit, BoolLit, NilLit,
    Ident, Binary, Unary,
    Call, Field, Index,
    ArrayLit, ListComp, DictComp, MapLit, FunctionLit, Paren, Range
};

struct ComprehensionClause {
    std::vector<std::string> targets;
    ExprPtr iterable;
    std::vector<ExprPtr> filters;
};

struct StrPart {
    std::string text;      // literal text (escapes decoded)
    ExprPtr expr;          // interpolated expression (nullptr if absent)
};

struct Expr {
    ExprKind kind = ExprKind::IntLit;
    Pos pos;

    long long intVal = 0;  // IntLit
    double floatVal = 0;   // FloatLit
    bool boolVal = false;  // BoolLit
    std::vector<StrPart> strParts;   // StringLit
    std::string name;      // Ident / Call callee name / Field name
    std::string op;        // Binary / Unary operator

    ExprPtr a, b;          // Binary: lhs/rhs; Unary: operand (a); Field: obj (a); Index: obj (a) & idx (b)
    std::vector<ExprPtr> args;          // Call args / ArrayLit elements / MapLit values
    std::vector<ComprehensionClause> comprehension; // ListComp / DictComp clauses, in source order
    std::vector<std::string> fieldNames; // MapLit keys (parallel to args)
    Pos pos_str;
    std::shared_ptr<FuncDef> function; // anonymous function literal

    explicit Expr(ExprKind k, Pos p) : kind(k), pos(std::move(p)) {}
};

// ---------- statements ----------
enum class StmtKind {
    Assign, CompoundAssign, Destructure,
    If, While, For, Return, Break, Continue,
    Block, ExprStmt, Try, Import
};

struct Stmt {
    StmtKind kind = StmtKind::ExprStmt;
    Pos pos;

    std::string name;      // Assignment / Param name / For loop variable
    std::string name2;     // optional second for-in variable (map key/value)
    std::vector<std::string> names; // destructuring declaration names
    std::string op;        // CompoundAssign operator
    TypeSpec typeAnn;      // optional annotation on a binding
    bool hasTypeAnn = false;
    TypeSpec effectiveTypeAnn; // inherited annotation for later assignments (set by semantic checker)
    bool hasEffectiveTypeAnn = false;
    bool isConst = false;  // `const name = ...` / `const [a, b] = ...`: binding may not be reassigned, value is deep-frozen
    bool isExport = false; // top-level `export` declaration: visible to importers of this module
    std::vector<std::string> platforms; // compile-time platform tags (`windows const X = ...`); empty = all platforms
    // Import statement payload (StmtKind::Import, top level only):
    std::string modPath;   // path exactly as written ("math", "./geo.pis", "./fast.cpp")
    std::string modLocal;  // namespace form (`import name from ...`): local binding name
    std::vector<std::pair<std::string, std::string>> modNames; // named form: (exported name, local alias)
    bool reexport = false; // `export { name } from "..."`: share the origin binding as this module's export (no local binding)
    std::string catchName; // try/catch optional error binding name
    bool hasCatch = false;
    bool hasFinally = false;

    ExprPtr expr;          // initializer / value / condition / return value / numeric-for start
    ExprPtr expr2;         // For: iterable or numeric-for limit
    ExprPtr target;        // Assign / CompoundAssign: target expression (Ident/Field/Index)
    bool numericFor = false;
    std::vector<StmtPtr> body;    // Block or control-flow body
    std::vector<StmtPtr> elseBody;    // If-else / catch body
    std::vector<StmtPtr> finallyBody; // try/finally cleanup body
    explicit Stmt(StmtKind k, Pos p) : kind(k), pos(std::move(p)) {}
};

// ---------- language ----------
struct Param {
    std::string name;
    TypeSpec typeAnn;
    bool hasTypeAnn = false;
    bool isConst = false;   // `const` parameter: cannot be reassigned in the body; value is frozen at entry
    Pos pos;
    bool byReference = false; // used internally for extension-method receivers
    std::shared_ptr<Expr> defaultExpr; // evaluated at call time when argument is absent
};

struct FuncDef {
    std::string name;
    std::vector<Param> params;
    bool extension = false;
    bool variadic = false;
    TypeSpec returnTypeAnn;
    bool hasReturnTypeAnn = false;
    // Try-statement arm bodies compile as separate functions: return/break/
    // continue inside them propagate to the enclosing statement through the
    // runtime flow slot (so `finally` still runs) instead of returning here.
    bool tryArm = false;
    bool isExport = false; // top-level `export function ...`: visible to importers of this module
    bool isAsync = false;  // `async function`: call returns a task; body suspends at `await`
    bool isThread = false; // `thread function`: call runs the body on an OS thread
    std::vector<std::string> platforms; // compile-time platform tags (`windows function f() {...}`); empty = all platforms
    std::vector<StmtPtr> body;
    Pos pos;
};

struct Program {
    std::vector<FuncDef> funcs;
    std::string file;
    bool scriptMode = false;
};

} // namespace piskra
