#pragma once

#include <memory>
#include <string>
#include <string>
#include <vector>

namespace piskra {

// ---------- positions & errors ----------
struct Pos {
    int line = 1, col = 1;
    std::string file = "<input>";
    std::string str() const { return file + ":" + std::to_string(line) + ":" + std::to_string(col); }
};

// ---------- types ----------
enum class TC { Int, Float, Bool, String, Array, Struct, Function, Void };

struct FunctionSig;
struct Type {
    TC cls = TC::Int;
    std::string structName;  // when cls == Struct
    std::shared_ptr<Type> elem = nullptr;  // when cls == Array
    std::shared_ptr<FunctionSig> signature = nullptr; // when cls == Function

    bool isScalar() const { return cls == TC::Int || cls == TC::Float || cls == TC::Bool; }
    bool isRef() const { return cls == TC::String || cls == TC::Array || cls == TC::Struct; }
    bool isVoid() const { return cls == TC::Void; }
    bool operator==(const Type& o) const;
    bool operator!=(const Type& o) const { return !(*this == o); }

    std::string name() const;
};

struct FunctionSig {
    std::vector<Type> params;
    Type result;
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
    Type type;             // filled by the type checker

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
    Block, ExprStmt
};

struct Stmt {
    StmtKind kind = StmtKind::ExprStmt;
    Pos pos;

    std::string name;      // Assignment / Param name / For loop variable
    std::string name2;     // optional second for-in variable (map key/value)
    std::vector<std::string> names; // destructuring declaration names
    std::string typeAnn;   // optional annotation text (for verification)
    std::string op;        // CompoundAssign operator

    ExprPtr expr;          // initializer / value / condition / return value / numeric-for start
    ExprPtr expr2;         // For: iterable or numeric-for limit
    ExprPtr target;        // Assign / CompoundAssign: target expression (Ident/Field/Index)
    bool numericFor = false;
    std::vector<StmtPtr> body;    // Block / If-then / While / For body
    std::vector<StmtPtr> elseBody;    // If-else
    explicit Stmt(StmtKind k, Pos p) : kind(k), pos(std::move(p)) {}
};

// ---------- language ----------
struct Param {
    std::string name;
    std::string typeAnn;   // optional, "" if none
    Pos pos;
    bool byReference = false; // used internally for extension-method receivers
};

struct StructField {
    std::string name;
    std::string typeAnn;   // "" if none (not allowed in struct definitions)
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
    std::string returnTypeAnn; // "" = not annotated
    std::vector<StmtPtr> body;
    Pos pos;
};

struct Program {
    std::vector<StructDef> structs;
    std::vector<FuncDef> funcs;
    std::string file;
    bool dynamicMode = false;
    bool scriptMode = false;
};

} // namespace piskra
