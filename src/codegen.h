#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>
#include "ast.h"
#include "typecheck.h"

namespace piskra {

// Generates QBE (ssa) code.
//
// Ownership model (see design notes):
//  - Strings/Arrays/Structs are owned by slots.
//  - Binding a fresh temp into a slot transfers ownership (no retain).
//  - Binding a borrowed temp (ident/field/element-read/call-arg) retains.
//  - Fresh temps are created eagerly; bindings consume them; anything not consumed at
//    statement end is released (statement-level cleanup).
//  - Struct release walks fields: String/Array fields released via $piskra_release,
//    then the struct is $piskra_free'd. Nested structs are NOT supported in v1.
//  - All slots are 8-byte alloc8; ref types are stored as the heap pointer; Int/Bool
//    as long; Float as double (stored with stored/loadd).
class Codegen {
public:
    Codegen(Program& prog, const std::map<std::string, Type>& returnTypes,
            const std::map<std::string, std::vector<Type>>& paramTypes)
        : prog_(prog), returnTypes_(returnTypes), paramTypes_(paramTypes) {}

    std::string emitProgram();

private:
    struct ExprVal {
        std::string qbe;
        Type type;
        bool isFresh = false;   // temp must be released if unbound
    };

    struct Hold {
        std::string slot;
        Type type;
        std::string structName;  // set when type is Struct
    };
    struct Scope {
        struct Symbol {
            std::string name;
            std::string slot;
            Type type;
            std::string structName;
        };
        std::vector<Symbol> symbols;
        std::vector<Hold> holders;
    };
    struct LoopFrame {
        std::string condLabel;
        std::string endLabel;
        std::string contLabel;  // label for the shared increment/back-edge block
        int bodyScopeDepth;   // index of the body scope
    };

    Program& prog_;
    std::map<std::string, Type> returnTypes_;
    std::map<std::string, std::vector<Type>> paramTypes_;

    std::string source_;         // currently emitted function body text
    std::string data_;           // data section
    int tempCounter_ = 0;
    int slotCounter_ = 0;
    int labelCounter_ = 0;
    std::map<std::string, int> literalIndex_;

    struct PendingFresh { std::string temp; Type type; std::string structName; };
    std::vector<PendingFresh> stmtFreshTemps_;   // fresh temps created during current statement

    std::vector<Scope> scopes_;   // scope stack for the function body
    std::vector<LoopFrame> loops_;
    const FuncDef* curFunc_ = nullptr;

    // ---------- helpers ----------
    const StructDef* findStruct(const std::string& name) const;
    const StructField* findField(const StructDef& sd, const std::string& fname) const;
    int fieldOffset(const StructDef& sd, const std::string& fname) const;
    int structSize(const StructDef& sd) const;
    int fieldTypeCls(const StructDef& sd, int idx) const;  // TC of field at idx
    const FuncDef* findFunc(const std::string& name) const;
    Type resolvedReturnType(const FuncDef& fn) const;
    Type paramType(const Param& p) const;
    Type fieldType(const StructDef& sd, const std::string& fname) const;
    Type fieldTypeByIndex(const StructDef& sd, size_t idx) const;

    std::string freshTemp();
    std::string freshSlot();
    std::string freshLabel(const std::string& prefix);
    std::string dataString(const std::string& content);

    void emit(const std::string& line);
    void emitLabel(const std::string& label);

    static std::string qbeTypeOf(const Type& t);
    bool isRefType(const Type& t) const {
        return t.cls == TC::String || t.cls == TC::Array || t.cls == TC::Struct;
    }

    // ---------- scope ops ----------
    void pushScope();
    void popScope();                  // release all holders, pop scope
    void releaseHolder(const Hold& h);
    void releaseAllScopes();
    void dropBodyScopes(int depth);
    // emit runtime releases for holders in scopes at or deeper than depth
    // WITHOUT mutating the scope stack (used at break/continue points)
    void emitReleasesForDepth(int depth);   // release scopes from depth to top (loop body)

    // lookups
    std::string findSlot(const std::string& name) const;
    Scope::Symbol findSymbol(const std::string& name) const;

    // ---------- fresh-temp lifecycle ----------
    void recordFresh(const std::string& temp, const Type& type);
    void forgetFresh(const std::string& temp);
    void releaseUnconsumedFreshTemps(size_t baseline);

    // ---------- bindings ----------
    void allocSlot(std::string& slotOut);
    void bindValue(const std::string& slot, const ExprVal& val);
    void storeScalar(const std::string& slot, const std::string& qbe);
    void storeFloat(const std::string& slot, const std::string& qbe);

    // ---------- expression emission ----------
    ExprVal emitExpr(const Expr& e);
    ExprVal evalIdent(const Expr& e);
    ExprVal evalBinary(const Expr& e);
    ExprVal evalUnary(const Expr& e);
    ExprVal evalLogical(const Expr& e, const ExprVal& L, const ExprVal& R, const std::string& op);
    ExprVal evalCall(const Expr& e);
    ExprVal evalField(const Expr& e);
    ExprVal evalIndex(const Expr& e);
    ExprVal evalArrayLit(const Expr& e);
    ExprVal evalStructLit(const Expr& e);
    ExprVal evalStringLit(const Expr& e);
    ExprVal stringify(const ExprVal& arg);   // convert arg to string (fresh)

    // ---------- statements ----------
    void emitBlock(const std::vector<StmtPtr>& stmts);
    void emitStmt(const Stmt& s);
    void emitLetVar(const Stmt& s, bool var);
    void emitAssign(const Stmt& s);
    void emitIf(const Stmt& s);
    void emitWhile(const Stmt& s);
    void emitFor(const Stmt& s);
    void emitReturn(const Stmt& s);
    void emitBreak(const Stmt& s);
    void emitContinue(const Stmt& s);

    // ---------- internal ----------
    void emitStructRelease(const std::string& slot, const std::string& structName);
    void emitStructReleaseValue(const std::string& valTemp, const std::string& structName);
    ExprVal structCopy(const std::string& structName, const std::string& srcTemp);
    ExprVal strCopy(const std::string& src);
    ExprVal arrayCopy(const Type& arrType, const std::string& src);
    ExprVal evalBuiltin(const Expr& e);
    ExprVal evalUserCall(const Expr& e);

    // ---------- main entry ----------
    std::string emitFunction(const FuncDef& fn);
};

} // namespace piskra
