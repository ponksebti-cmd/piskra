#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>
#include "ast.h"

namespace piskra {
class DynamicCodegen {
public:
    explicit DynamicCodegen(Program& program) : program_(program) {}
    std::string emitProgram();
private:
    struct Loop { std::string cont; std::string end; };
    Program& program_;
    std::map<const FuncDef*, int> functionIds_;
    std::map<std::string, int> strings_;
    std::vector<const FuncDef*> functions_;
    std::vector<Loop> loops_;
    std::set<std::string> nativeIntVars_;
    std::map<std::string, std::string> nativeIntSlots_;
    std::set<std::string> nativeValueVars_;
    std::set<std::string> nativeMapVars_;
    std::map<std::string, std::string> nativeValueSlots_;
    std::set<std::string> stringBuilderVars_;
    std::map<std::string, std::string> stringBuilderSlots_;
    std::set<std::string> guardedIntVars_;
    std::map<std::string, std::string> guardedIntFlags_;
    std::map<std::string, const FuncDef*> inlineIntFunctions_;
    std::map<std::string, std::string> nativeIntBindings_;
    std::set<std::string> inlineIntShadowedNames_;
    std::set<std::string> knownEnvironmentNames_;
    int blockDepth_ = 0;
    bool stablePushBuiltin_ = false;
    bool allowUnlockedMapReads_ = false;
    std::string code_;
    std::string data_;
    int temp_ = 0;
    int label_ = 0;
    int scope_ = 0;
    int stringCounter_ = 0;

    void collectFunctions();
    void prepareInlineIntFunctions();
    bool canInlineIntCall(const Expr& expr) const;
    void collectExpr(const Expr& expr);
    void collectStmts(const std::vector<StmtPtr>& stmts);
    std::string emitFunction(const FuncDef& fn);
    void discoverNativeIntLocals(const FuncDef& fn);
    void discoverNativeValueLocals(const FuncDef& fn);
    void discoverStringBuilders(const FuncDef& fn);
    void discoverGuardedIntLocals(const FuncDef& fn);
    std::string referenceIdent(const std::string& name, const std::string& env);
    bool isNativeIntExpr(const Expr& expr) const;
    bool isNativeBoolExpr(const Expr& expr) const;
    std::string nativeIntExpr(const Expr& expr);
    std::string nativeBoolExpr(const Expr& expr);
    bool needsChildEnvironment(const std::vector<StmtPtr>& stmts) const;
    bool canReuseIterationEnvironment(const std::vector<StmtPtr>& stmts, const std::string& first, const std::string& second) const;
    std::string expr(const Expr& expr, const std::string& env);
    std::string comprehension(const Expr& expr, const std::string& env);
    void stmt(const Stmt& stmt, const std::string& env);
    void block(const std::vector<StmtPtr>& stmts, const std::string& env);
    std::string temp();
    std::string label(const std::string& prefix);
    std::string dataString(const std::string& text);
    void emit(const std::string& line);
    void emitLabel(const std::string& name);
    std::string argVector(const std::vector<std::string>& args);
};
}
