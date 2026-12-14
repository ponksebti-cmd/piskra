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
    ArrayLit, ListComp, DictComp, StructLit, MapLit, FunctionLit, Paren, Range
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
    std::vector<ExprPtr> args;          // Call args / ArrayLit elements / StructLit values
    std::vector<ComprehensionClause> comprehension; // ListComp / DictComp clauses, in source order
    std::vector<std::string> fieldNames; // StructLit field names (parallel to args)
    Pos pos_str;
    std::shared_ptr<FuncDef> function; // anonymous function literal

    explicit Expr(ExprKind k, Pos p) : kind(k), pos(std::move(p)) {}
};

// ---------- statements ----------
enum class StmtKind {
    Assign, CompoundAssign, Destructure,
    If, While, For, Return, Break, Continue,
    Block, ExprStmt, Try
};

struct Stmt {
    StmtKind kind = StmtKind::ExprStmt;
    Pos pos;

    std::string name;      // Assignment / Param name / For loop variable
    std::string name2;     // optional second for-in variable (map key/value)
    std::vector<std::string> names; // destructuring declaration names
    std::string op;        // CompoundAssign operator
    std::string typeAnn;   // optional annotation on a binding/return/field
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
    std::string typeAnn;   // optional legacy annotation, ignored
    Pos pos;
    bool byReference = false; // used internally for extension-method receivers
};

struct StructField {
    std::string name;
    std::string typeAnn;   // optional legacy annotation, ignored
    Pos pos;
};

struct StructDef {
    std::string name;
    std::vector<StructField> fields;
    Pos pos;
};

struct FuncDef {
    std::string name;
    std::vector<Param> params;
    bool extension = false;
    bool variadic = false;
    std::string returnTypeAnn; // optional legacy annotation, ignored
    // Try-statement arm bodies compile as separate functions: return/break/
    // continue inside them propagate to the enclosing statement through the
    // runtime flow slot (so `finally` still runs) instead of returning here.
    bool tryArm = false;
    std::vector<StmtPtr> body;
    Pos pos;
};

struct Program {
    std::vector<StructDef> structs;
    std::vector<FuncDef> funcs;
    std::string file;
    bool scriptMode = false;
};

} // namespace piskra
