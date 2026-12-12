#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>
#include "ast.h"

namespace piskra {

// Type checker: fills `type` on each expression node and validates the program.
class TypeChecker {
public:
    explicit TypeChecker(Program& program);

    void check();

    // Resolved return types of functions (function name -> Type), set by check().
    std::map<std::string, Type> resolvedReturnTypes;
    std::map<std::string, std::vector<Type>> resolvedParamTypes;

private:
    struct Symbol {
        std::string name;
        Type type;
        bool assignable;  // true for var (mutable), false for let/param/for
        Pos pos;
    };
    struct Scope {
        std::vector<Symbol> symbols;
    };

    Program& prog_;
    std::vector<Scope> scopes_;
    const FuncDef* curFunc_ = nullptr;

    const StructDef* findStruct(const std::string& name) const;
    const FuncDef* findFunc(const std::string& name) const;
    bool isBuiltin(const std::string& name) const;

    Type resolveTypeAnn(const std::string& ann, Pos pos) const;
    Type unifyArithmetic(const Type& a, const Type& b, const std::string& op, Pos pos) const;

    Symbol* lookup(const std::string& name);
    Symbol* lookupGuard(const std::string& name, Pos pos);

    Type infer(Expr& e);
    void checkStmts(const FuncDef* fn, std::vector<StmtPtr>& stmts);
    Type inferTarget(const Expr& target);
    Type annotatedReturnType(const FuncDef& fn);
    void checkBuiltinCall(const Expr& e, std::vector<Type>& argTypes);
};

} // namespace piskra
