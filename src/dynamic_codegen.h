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
    /* Module mode: this program is one module of a multi-file build.
       symPrefix (e.g. "2_") namespaces every emitted QBE symbol so several
       modules link into one binary; importKeys maps each import path as
       written in this file to its registry key; emitMain/entryKey select
       the entry module whose $main boots the runtime and runs the graph. */
    void setModuleMode(const std::string& symPrefix, const std::map<std::string, std::string>& importKeys, bool emitMain, const std::string& entryKey);
private:
    struct Loop { std::string cont; std::string end; std::string mark; };
    Program& program_;
    std::map<const FuncDef*, int> functionIds_;
    std::string symPrefix_;
    bool moduleMode_ = false;
    bool emitMain_ = false;
    std::string entryKey_;
    std::map<std::string, std::string> importKeys_;
    std::set<std::string> exportedNames_;
    std::set<std::string> importedNames_;
    std::string fnName(int id) const { return "$piskra_fn_" + symPrefix_ + std::to_string(id); }
    std::string dispatchName(int id) const { return "$piskra_dispatch_" + symPrefix_ + std::to_string(id); }
    std::set<const FuncDef*> integerSpecializations_;
    bool emitIntegerSpecialization_ = false;
    std::map<std::string, int> strings_;
    std::vector<const FuncDef*> functions_;
    std::vector<std::shared_ptr<FuncDef>> armStorage_; /* try/catch/finally arms compiled as functions */
    struct TryArms { int tryId = -1; int catchId = -1; int finallyId = -1; };
    std::map<const Stmt*, TryArms> tryArms_;
    std::vector<Loop> loops_;
    std::set<std::string> nativeIntVars_;
    std::map<std::string, std::string> nativeIntSlots_;
    std::set<std::string> nativeValueVars_;
    std::set<std::string> paramSlotVars_; /* params mirrored into QBE slots (env cell still owns the value) */
    std::set<std::string> paramNoEnvVars_; /* slotted params never assigned in the body: no env cell is created (rooted via p_own_borrowed) */
    bool frameless_ = false; /* current function needs no frame environment at all */
    std::set<std::string> loopSlotVars_;  /* while/for-body locals mirrored into QBE slots (env cell still owns the value) */
    std::set<std::string> loopSlotBareVars_; /* loop slots whose loop body has no try: env store may be skipped (slot is the only reader) */
    std::set<std::string> rootSlotVars_;  /* root-assigned locals mirrored into QBE slots (env cell still owns the value) */
    std::set<std::string> nativeMapVars_;
    std::map<std::string, std::map<std::string, long long>> staticMapIntFields_;
    std::map<std::string, std::string> nativeValueSlots_;
    std::set<std::string> stringBuilderVars_;
    std::map<std::string, std::string> stringBuilderSlots_;
    std::set<std::string> guardedIntVars_;
    std::map<std::string, std::string> guardedIntFlags_;
    std::map<std::string, std::string> fastLoopValueSlots_; /* borrowed boxed fallback value rooted by the iteration cell */
    std::map<std::string, const FuncDef*> inlineIntFunctions_;
    std::map<std::string, std::string> nativeIntBindings_;
    std::set<std::string> inlineIntShadowedNames_;
    std::set<std::string> knownEnvironmentNames_;
    struct HoistedGuard { std::string ok; std::string rhsPre; std::string loopVar; bool usesLoopVar = false; };
    std::map<const Stmt*, HoistedGuard> hoistedGuards_;
    std::set<const Stmt*> fastForStmts_;
    std::string fastOkTemp_;
    bool hasConcurrency_ = false;
    int icCounter_ = 0;
    int blockDepth_ = 0;
    std::set<std::string> stableBuiltins_; /* builtins that no binding site in the program can shadow */
    std::set<std::string> stableDirectFunctions_; /* functions never rebound or exposed via globals() */
    std::string directCallGlobalEnv_;
    bool allowUnlockedMapReads_ = false;
    std::string code_;
    std::string data_;
    int temp_ = 0;
    int label_ = 0;
    int scope_ = 0;
    int stringCounter_ = 0;
    std::string fnMark_;
    bool armFlow_ = false;       /* resource-stack mark at the current function entry */
    std::string fnReturnType_; /* return annotation descriptor of the current function ("" = none) */
    /* Compile-time literal facts for the function being emitted: value of a
       `const` (or provably never-mutated) integer binding, integer fields of
       an immutable map literal, elements of an immutable integer list
       literal, and lengths of immutable list/map/string literals. Reads of
       these facts fold to constants, the same treatment struct fields used
       to get. */
    std::map<std::string, long long> constIntValues_;
    std::map<std::string, std::map<std::string, long long>> literalMapIntFields_;
    std::map<std::string, std::vector<long long>> literalListIntValues_;
    std::map<std::string, long long> literalLengths_;

    void collectFunctions();
    void prepareInlineIntFunctions();
    bool canInlineIntCall(const Expr& expr) const;
    void collectExpr(const Expr& expr, const FuncDef* owner);
    void collectStmts(const std::vector<StmtPtr>& stmts, const FuncDef* owner);
    std::string emitFunction(const FuncDef& fn);
    void discoverLiteralFacts(const FuncDef& fn);
    bool constIntExprValue(const Expr& e, long long& out) const;
    void discoverNativeIntLocals(const FuncDef& fn);
    void discoverNativeValueLocals(const FuncDef& fn);
    void discoverStringBuilders(const FuncDef& fn);
    void discoverGuardedIntLocals(const FuncDef& fn);
    void discoverSlotLocals(const FuncDef& fn);
    void discoverFastForLoops(const FuncDef& fn);
    bool fastForEligible(const FuncDef& fn, const Stmt& loop);
    bool stmtMayAllocate(const Stmt& s);
    bool loopBodyMayAllocate(const std::vector<StmtPtr>& body);
    bool loopVarObservedElsewhere(const FuncDef& fn, const Stmt& loop, const std::string& name);
    bool loopBodyEnvSafe(const std::vector<StmtPtr>& body, const std::set<std::string>& boundBefore);
    bool spawnArgUsesName(const std::vector<StmtPtr>& body, const std::string& name);
    void emitHoistedGuards(const std::vector<StmtPtr>& body, const std::string& loopVar, bool numericLoop, bool eligible, const std::string& env);
    bool loopBodyPureForHoist(const std::vector<StmtPtr>& body, const std::set<std::string>& sources, const Stmt* compound, const std::string& target);
    bool matchTypeTest(const Expr& e, const Expr*& call, const Expr*& lit) const;
    bool emitTypeTestTruth(const Expr& e, const std::string& env, std::string& truth);
    std::string icDataSlot();
    void emitICRead(const std::string& out, const std::string& obj, const std::string& key, bool field);
    /* Inline tagged-SMI integer arithmetic for + - * / %: when BOTH operands are
       small tagged integers (low bit set), compute the result with raw shifts
       and fall back to the runtime operator only on a non-integer operand or an
       integer overflow. Avoids the p_add/p_sub/p_mul/p_div/p_mod call, the
       meta_arith dispatch, and the resource-stack own() on the common integer
       case. Semantically identical to the runtime (raw_int encodes in-range
       integers; out-of-range / non-int falls back to the same runtime helper). */
    void emitInlineArith(const std::string& out, const std::string& a, const std::string& b, char op);
    /* Load the runtime tag of `obj` (a PValue* that may be a tagged small
       integer) into `out` WITHOUT dereferencing a tagged int. The tag word
       sits at offset 0 of a heap PValue; a true tagged int carries its value
       in the pointer's low bit and is not a heap object, so reading offset 0
       would fault. We test the low bit first: set => V_INT, else load the
       heap tag word. */
    void emitTagOf(const std::string& out, const std::string& obj);
    void emitPackedIntLoad(const std::string& out, const std::string& items, const std::string& index, const std::string& width);
    void emitPackedIntStore(const std::string& items, const std::string& index, const std::string& value, const std::string& width);
    void emitIntWidthFitGuard(const std::string& value, const std::string& width, const std::string& successLabel, const std::string& failLabel);
    void emitGuardedIntListIndex(const std::string& out, const std::string& obj, const std::string& rawIndex);
    void emitGuardedIntListPush(const std::string& out, const std::string& list, const std::string& value);
    void emitGuardedIntListIndexSet(const std::string& obj, const std::string& rawIndex, const std::string& rawValue, bool boolean);
    std::string emitConstDivMod(const std::string& x, long long d, bool wantRem);
    std::string emitGuardedConstDivMod(const std::string& left, long long d, bool isMod);
    void emitDivZeroGuard(const std::string& divisor, bool isMod);
    std::string referenceIdent(const std::string& name, const std::string& env);
    bool isNativeIntExpr(const Expr& expr) const;
    bool isNativeBoolExpr(const Expr& expr) const;
    std::string nativeIntExpr(const Expr& expr);
    std::string nativeBoolExpr(const Expr& expr, const std::string& env);
    /* If `s` is a `for x in range(...)` loop whose counter can be a native
       up-counter (1 or 2 args, or 3 with a literal step of 1) and `range` is
       the unshadowed builtin, set *lo and *hi to the bound expressions (lo may
       be null for the one-arg form) and return true. The caller routes such
       loops through the same native-counter code path as `for i = lo, hi`. */
    bool rangeForBounds(const Stmt& s, const Expr*& lo, const Expr*& hi) const;
    bool loopBindingSafe(const Stmt& loop) const;
    bool needsChildEnvironment(const std::vector<StmtPtr>& stmts) const;
    bool canReuseIterationEnvironment(const std::vector<StmtPtr>& stmts, const std::string& first, const std::string& second) const;
    void emitTypeCheck(const std::string& value, const std::string& descriptor);
    void emitStmtTypeCheck(const Stmt& stmt, const std::string& value);
    void releaseStringBuilders();
    std::string expr(const Expr& expr, const std::string& env);
    std::string comprehension(const Expr& expr, const std::string& env);
    void stmt(const Stmt& stmt, const std::string& env);
    void block(const std::vector<StmtPtr>& stmts, const std::string& env);
    std::string temp();
    std::string label(const std::string& prefix);
    std::string dataString(const std::string& text);
    void emit(const std::string& line);
    void emitFlowReturnless(const char* flowFn);
    void emitLabel(const std::string& name);
    std::string argVector(const std::vector<std::string>& args);
};
}
