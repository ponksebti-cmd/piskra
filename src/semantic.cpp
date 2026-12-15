#include "semantic.h"
#include "util.h"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <functional>
#include <vector>

namespace piskra {
namespace {

using TK = TypeSpec::Kind;

TypeSpec namedType(const char* name) { return TypeSpec::named(name); }
TypeSpec stringType() { return namedType("String"); }
TypeSpec intType() { return namedType("Int"); }
TypeSpec boolType() { return namedType("Bool"); }
TypeSpec nilType() { return namedType("Nil"); }
TypeSpec floatType() { return namedType("Float"); }
TypeSpec numberType() { return namedType("Number"); }

TypeSpec unionOf(std::vector<TypeSpec> parts) {
    std::vector<TypeSpec> flat;
    for (auto& part : parts) {
        if (part.isAny()) return TypeSpec::any();
        if (part.kind == TK::Union) {
            for (auto& sub : part.args) flat.push_back(std::move(sub));
        } else flat.push_back(std::move(part));
    }
    std::vector<TypeSpec> uniq;
    for (auto& part : flat) {
        bool dup = false;
        for (const auto& seen : uniq) if (seen.str() == part.str()) { dup = true; break; }
        if (!dup) uniq.push_back(std::move(part));
    }
    if (uniq.empty()) return TypeSpec::any();
    if (uniq.size() == 1) return std::move(uniq.front());
    TypeSpec uni;
    uni.kind = TK::Union;
    uni.args = std::move(uniq);
    return uni;
}

bool isNumericName(const TypeSpec& t) {
    return t.kind == TK::Named && (t.name == "Int" || t.name == "Float" || t.name == "Number");
}

// True when a value of type `actual` may be used where `expected` is required.
bool assignableTo(const TypeSpec& expected, const TypeSpec& actual) {
    if (expected.isAny() || actual.isAny()) return true;
    if (actual.kind == TK::Union) {
        for (const auto& part : actual.args) if (!assignableTo(expected, part)) return false;
        return true;
    }
    if (expected.kind == TK::Union) {
        for (const auto& part : expected.args) if (assignableTo(part, actual)) return true;
        return false;
    }
    if (expected.kind == TK::Named) {
        if (actual.kind != TK::Named || !actual.args.empty()) return false;
        if (expected.name == "Int") return actual.name == "Int";
        if (expected.name == "Float" || expected.name == "Number")
            return actual.name == "Int" || actual.name == "Float" || actual.name == "Number";
        return expected.name == actual.name;
    }
    if (expected.kind == TK::List) {
        if (actual.kind != TK::List) return false;
        if (expected.args.empty() || actual.args.empty()) return true;
        return assignableTo(expected.args[0], actual.args[0]);
    }
    if (expected.kind == TK::Map) {
        if (actual.kind != TK::Map) return false;
        if (expected.args.size() < 2 || actual.args.size() < 2) return true;
        return assignableTo(expected.args[0], actual.args[0]) &&
               assignableTo(expected.args[1], actual.args[1]);
    }
    if (expected.kind == TK::Function) {
        if (actual.kind != TK::Function) return false;
        if (expected.bareFunction || actual.bareFunction) return true;
        if (!actual.variadic && !expected.variadic && actual.args.size() != expected.args.size())
            return false;
        // Parameters are contravariant: the actual function must accept the
        // expected function's parameter types.
        size_t shared = std::min(actual.args.size(), expected.args.size());
        for (size_t i = 0; i < shared; ++i)
            if (!assignableTo(actual.args[i], expected.args[i])) return false;
        if (expected.returnType && actual.returnType)
            return assignableTo(*expected.returnType, *actual.returnType);
        return true;
    }
    return false;
}

std::string numericJoinName(const TypeSpec& a, const TypeSpec& b, bool division) {
    if (!isNumericName(a) || !isNumericName(b)) return "";
    if (division && a.name == "Int" && b.name == "Int") return "Int";
    if (a.name == "Float" || b.name == "Float") return "Float";
    if (a.name == "Number" || b.name == "Number") return "Number";
    return "Int";
}

TypeSpec binaryResultType(const std::string& op, const TypeSpec& lt, const TypeSpec& rt) {
    if (op == "..") return stringType();
    if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
        op == "in" || op == "&&" || op == "||" || op == "and" || op == "or") return boolType();
    if (op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>" || op == "%") return intType();
    if (op == "+") {
        if (lt.isNamed("String") || rt.isNamed("String")) return stringType();
        std::string joined = numericJoinName(lt, rt, false);
        return joined.empty() ? TypeSpec::any() : namedType(joined.c_str());
    }
    if (op == "-" || op == "*") {
        std::string joined = numericJoinName(lt, rt, false);
        return joined.empty() ? TypeSpec::any() : namedType(joined.c_str());
    }
    if (op == "/") {
        std::string joined = numericJoinName(lt, rt, true);
        return joined.empty() ? TypeSpec::any() : namedType(joined.c_str());
    }
    return TypeSpec::any();
}

TypeSpec indexResultType(const TypeSpec& obj) {
    if (obj.kind == TK::List) return obj.args.empty() ? TypeSpec::any() : obj.args[0];
    if (obj.kind == TK::Map) return obj.args.size() >= 2 ? obj.args[1] : TypeSpec::any();
    if (obj.isNamed("String")) return stringType();
    return TypeSpec::any();
}

TypeSpec iterationKeyType(const TypeSpec& obj) {
    if (obj.kind == TK::Map) return obj.args.empty() ? TypeSpec::any() : obj.args[0];
    if (obj.kind == TK::List || obj.isNamed("String")) return intType();
    return TypeSpec::any();
}

std::string rootIdentName(const Expr& e) {
    const Expr* cur = &e;
    while (cur) {
        if (cur->kind == ExprKind::Paren) { cur = cur->a.get(); continue; }
        if (cur->kind == ExprKind::Ident) return cur->name;
        if (cur->kind == ExprKind::Field || cur->kind == ExprKind::Index) { cur = cur->a.get(); continue; }
        return "";
    }
    return "";
}

bool isMutatingField(const std::string& name) {
    return name == "add" || name == "append" || name == "insert" || name == "remove" || name == "removeAt";
}

struct Binding {
    bool isConst = false;
    bool isImport = false; // imported binding: readable everywhere, never assignable
    bool hasAnn = false;
    TypeSpec ann;
    bool hasKnown = false;
    TypeSpec known;
    const FuncDef* declaredFunc = nullptr;
    bool isBuiltin = false;
};

struct Scope {
    std::map<std::string, Binding> bindings;
};

class Checker {
public:
    explicit Checker(Program& prog) : prog_(prog) {}

    void run() {
        collectProgramFacts();
        computeMutatedParams();
        scopes_.push_back(std::make_shared<Scope>());
        registerGlobals();
        for (const auto& fn : prog_.funcs) checkFuncDef(fn);
    }

private:
    Program& prog_;
    std::vector<std::shared_ptr<Scope>> scopes_;
    std::set<std::string> boundAnywhere_;
    std::set<std::string> importedNames_;
    std::set<std::string> assignedAnywhere_;
    std::set<std::string> extensionNames_;
    std::map<std::string, const FuncDef*> declaredByName_;
    std::set<std::string> ambiguousFuncs_;
    std::map<const FuncDef*, std::vector<char>> mutatedParams_;
    bool suppressUndefined_ = false;
    int loopDepth_ = 0;
    struct RetCtx { bool has = false; TypeSpec ann; };
    std::vector<RetCtx> retStack_;

    [[noreturn]] static void fail(const Pos& pos, const std::string& msg) {
        throw CompileError(msg, pos);
    }

    // ---------- prepasses ----------
    void collectProgramFacts() {
        for (const auto& fn : prog_.funcs) {
            if (fn.extension) extensionNames_.insert(fn.name);
            else {
                boundAnywhere_.insert(fn.name);
                if (declaredByName_.count(fn.name)) ambiguousFuncs_.insert(fn.name);
                else declaredByName_[fn.name] = &fn;
            }
        }
        for (const auto& fn : prog_.funcs) collectFuncFacts(fn);
        for (const char* name : builtinNamesConstList()) boundAnywhere_.insert(name);
        boundAnywhere_.insert("ErrorType");
        suppressUndefined_ = programUsesGlobals();
    }
    static const std::vector<const char*>& builtinNamesConstList() {
        static const std::vector<const char*> names = {
            "range", "print", "puts", "len", "str", "int", "float", "push", "pop",
            "type", "copy", "globals", "sort", "reverse", "slice", "concat",
            "indexOf", "has", "join", "map", "filter", "reduce", "any", "all",
            "sum", "min", "max", "keys", "values", "delete", "merge", "get",
            "split", "trim", "replace", "startsWith", "endsWith", "toLower",
            "toUpper", "repeat", "substring", "ord", "chr", "abs", "floor",
            "ceil", "round", "sqrt", "pow", "warn", "error", "throw", "memoryStats",
            "wait", "input", "clear", "exit"
        };
        return names;
    }

    void collectFuncFacts(const FuncDef& fn) {
        for (const auto& param : fn.params) boundAnywhere_.insert(param.name);
        if (fn.variadic) boundAnywhere_.insert("...");
        collectStmtFacts(fn.body);
    }
    void collectStmtFacts(const std::vector<StmtPtr>& stmts) {
        for (const auto& s : stmts) {
            if ((s->kind == StmtKind::Assign || s->kind == StmtKind::CompoundAssign) &&
                s->target && s->target->kind == ExprKind::Ident) {
                boundAnywhere_.insert(s->target->name);
                assignedAnywhere_.insert(s->target->name);
            }
            if (s->kind == StmtKind::For) {
                if (!s->name.empty()) boundAnywhere_.insert(s->name);
                if (!s->name2.empty()) boundAnywhere_.insert(s->name2);
            }
            if (s->kind == StmtKind::Destructure)
                for (const auto& name : s->names) boundAnywhere_.insert(name);
            if (s->kind == StmtKind::Import && !s->reexport) {
                if (!s->modLocal.empty()) { boundAnywhere_.insert(s->modLocal); importedNames_.insert(s->modLocal); }
                for (const auto& pr : s->modNames) { boundAnywhere_.insert(pr.second); importedNames_.insert(pr.second); }
            }
            if (s->kind == StmtKind::Try && !s->catchName.empty())
                boundAnywhere_.insert(s->catchName);
            if (s->expr) collectExprFacts(*s->expr);
            if (s->expr2) collectExprFacts(*s->expr2);
            if (s->target) collectExprFacts(*s->target);
            collectStmtFacts(s->body);
            collectStmtFacts(s->elseBody);
            collectStmtFacts(s->finallyBody);
        }
    }
    void collectExprFacts(const Expr& e) {
        for (const auto& clause : e.comprehension) {
            for (const auto& target : clause.targets) boundAnywhere_.insert(target);
            if (clause.iterable) collectExprFacts(*clause.iterable);
            for (const auto& filter : clause.filters) if (filter) collectExprFacts(*filter);
        }
        if (e.a) collectExprFacts(*e.a);
        if (e.b) collectExprFacts(*e.b);
        for (const auto& arg : e.args) if (arg) collectExprFacts(*arg);
        for (const auto& part : e.strParts) if (part.expr) collectExprFacts(*part.expr);
        if (e.function) collectFuncFacts(*e.function);
    }

    bool programUsesGlobals() {
        bool found = false;
        std::function<void(const Expr&)> scanExpr;
        std::function<void(const std::vector<StmtPtr>&)> scanStmts;
        scanExpr = [&](const Expr& e) {
            if (found) return;
            if ((e.kind == ExprKind::Ident && e.name == "globals") ||
                (e.kind == ExprKind::Call && e.name == "globals")) { found = true; return; }
            if (e.a) scanExpr(*e.a);
            if (e.b) scanExpr(*e.b);
            for (const auto& arg : e.args) if (arg) scanExpr(*arg);
            for (const auto& part : e.strParts) if (part.expr) scanExpr(*part.expr);
            for (const auto& clause : e.comprehension) {
                if (clause.iterable) scanExpr(*clause.iterable);
                for (const auto& filter : clause.filters) if (filter) scanExpr(*filter);
            }
            if (e.function) scanStmts(e.function->body);
        };
        scanStmts = [&](const std::vector<StmtPtr>& stmts) {
            for (const auto& s : stmts) {
                if (found) return;
                if (s->expr) scanExpr(*s->expr);
                if (s->expr2) scanExpr(*s->expr2);
                if (s->target) scanExpr(*s->target);
                scanStmts(s->body);
                scanStmts(s->elseBody);
                scanStmts(s->finallyBody);
            }
        };
        for (const auto& fn : prog_.funcs) scanStmts(fn.body);
        return found;
    }

    // A parameter is "mutated" when the function provably mutates the object
    // passed for it (field/index writes, push/pop/delete, mutating methods,
    // or forwarding it to another parameter-mutating known function).
    void computeMutatedParams() {
        for (const auto& fn : prog_.funcs)
            mutatedParams_[&fn].assign(fn.params.size(), 0);
        for (size_t round = 0; round <= prog_.funcs.size() + 1; ++round) {
            bool changed = false;
            for (const auto& fn : prog_.funcs) {
                auto& marks = mutatedParams_[&fn];
                std::function<void(const Expr&, bool)> scanExpr;
                std::function<void(const std::vector<StmtPtr>&, bool)> scanStmts;
                scanExpr = [&](const Expr& e, bool inClosure) {
                    if (e.kind == ExprKind::Call && !e.a && !e.name.empty()) {
                        auto declIt = declaredByName_.find(e.name);
                        bool shadowedByParam = false;
                        for (const auto& param : fn.params) if (param.name == e.name) shadowedByParam = true;
                        if (!shadowedByParam && declIt != declaredByName_.end() &&
                            !ambiguousFuncs_.count(e.name) && !assignedAnywhere_.count(e.name)) {
                            const FuncDef* callee = declIt->second;
                            const auto& calleeMarks = mutatedParams_[callee];
                            size_t shared = std::min(e.args.size(), callee->params.size());
                            for (size_t i = 0; i < shared && i < marks.size(); ++i) {
                                if (!calleeMarks[i]) continue;
                                std::string root = rootIdentName(*e.args[i]);
                                for (size_t pi = 0; pi < fn.params.size(); ++pi) {
                                    if (fn.params[pi].name == root && !marks[pi]) { marks[pi] = 1; changed = true; }
                                }
                            }
                        }
                        if ((e.name == "push" || e.name == "pop" || e.name == "delete") && !e.args.empty()) {
                            std::string root = rootIdentName(*e.args[0]);
                            for (size_t pi = 0; pi < fn.params.size(); ++pi)
                                if (fn.params[pi].name == root && !marks[pi]) { marks[pi] = 1; changed = true; }
                        }
                    }
                    if (e.kind == ExprKind::Call && e.a && e.a->kind == ExprKind::Field &&
                        isMutatingField(e.a->name) && e.a->a) {
                        std::string root = rootIdentName(*e.a->a);
                        for (size_t pi = 0; pi < fn.params.size(); ++pi)
                            if (fn.params[pi].name == root && !marks[pi]) { marks[pi] = 1; changed = true; }
                    }
                    if (e.a) scanExpr(*e.a, inClosure);
                    if (e.b) scanExpr(*e.b, inClosure);
                    for (const auto& arg : e.args) if (arg) scanExpr(*arg, inClosure);
                    for (const auto& part : e.strParts) if (part.expr) scanExpr(*part.expr, inClosure);
                    for (const auto& clause : e.comprehension) {
                        if (clause.iterable) scanExpr(*clause.iterable, inClosure);
                        for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, inClosure);
                    }
                    if (e.function) {
                        bool litHasParam = false;
                        for (const auto& param : e.function->params)
                            for (const auto& outer : fn.params)
                                if (param.name == outer.name) litHasParam = true;
                        if (!litHasParam) scanStmts(e.function->body, true);
                    }
                };
                scanStmts = [&](const std::vector<StmtPtr>& stmts, bool inClosure) {
                    (void)inClosure;
                    for (const auto& s : stmts) {
                        if ((s->kind == StmtKind::Assign || s->kind == StmtKind::CompoundAssign) &&
                            s->target && s->target->kind != ExprKind::Ident) {
                            std::string root = rootIdentName(*s->target);
                            for (size_t pi = 0; pi < fn.params.size(); ++pi)
                                if (fn.params[pi].name == root && !marks[pi]) { marks[pi] = 1; changed = true; }
                        }
                        if ((s->kind == StmtKind::Assign || s->kind == StmtKind::CompoundAssign) &&
                            s->target && s->target->kind == ExprKind::Ident) {
                            for (size_t pi = 0; pi < fn.params.size(); ++pi) {
                                if (fn.params[pi].name == s->target->name && fn.params[pi].byReference && !marks[pi]) {
                                    marks[pi] = 1; changed = true;
                                }
                            }
                        }
                        if (s->expr) scanExpr(*s->expr, false);
                        if (s->expr2) scanExpr(*s->expr2, false);
                        if (s->target) scanExpr(*s->target, false);
                        scanStmts(s->body, inClosure);
                        scanStmts(s->elseBody, inClosure);
                        scanStmts(s->finallyBody, inClosure);
                    }
                };
                scanStmts(fn.body, false);
            }
            if (!changed) break;
        }
    }

    // ---------- scope helpers ----------
    Binding* lookup(const std::string& name) {
        for (size_t i = scopes_.size(); i-- > 0;) {
            auto found = scopes_[i]->bindings.find(name);
            if (found != scopes_[i]->bindings.end()) return &found->second;
        }
        return nullptr;
    }
    Binding& bindHere(const std::string& name) { return scopes_.back()->bindings[name]; }
    void pushScope() { scopes_.push_back(std::make_shared<Scope>()); }
    void popScope() { scopes_.pop_back(); }

    static TypeSpec signatureSpec(const FuncDef& fn) {
        TypeSpec spec;
        spec.kind = TK::Function;
        spec.pos = fn.pos;
        spec.variadic = fn.variadic;
        for (const auto& param : fn.params)
            spec.args.push_back(param.hasTypeAnn ? param.typeAnn : TypeSpec::any());
        if (fn.hasReturnTypeAnn) spec.returnType = std::make_shared<TypeSpec>(fn.returnTypeAnn);
        return spec;
    }

    void registerGlobals() {
        Scope& global = *scopes_.front();
        for (const char* name : builtinNamesConstList()) {
            Binding binding;
            binding.isBuiltin = !assignedAnywhere_.count(name);
            binding.hasKnown = true;
            TypeSpec bare;
            bare.kind = TK::Function;
            bare.bareFunction = true;
            binding.known = bare;
            global.bindings[name] = binding;
        }
        {
            Binding binding;
            binding.hasKnown = true;
            binding.known = TypeSpec::mapOf(stringType(), stringType());
            global.bindings["ErrorType"] = binding;
        }
        for (const auto& fn : prog_.funcs) {
            if (fn.extension) continue;
            Binding binding;
            binding.hasKnown = true;
            if (!ambiguousFuncs_.count(fn.name) && !assignedAnywhere_.count(fn.name)) {
                binding.declaredFunc = &fn;
                binding.known = signatureSpec(fn);
            } else {
                TypeSpec bare;
                bare.kind = TK::Function;
                bare.bareFunction = true;
                binding.known = bare;
            }
            global.bindings[fn.name] = binding;
        }
        for (const auto& name : importedNames_) {
            Binding binding;
            binding.isImport = true;
            global.bindings[name] = binding;
        }
    }

    // ---------- annotation validation ----------
    void validateTypeSpec(const TypeSpec& spec) {
        switch (spec.kind) {
            case TK::Any: return;
            case TK::Named: {
                static const std::set<std::string> known = {
                    "Int", "Float", "Number", "String", "Bool", "Nil", "Task", "Module"
                };
                if (!known.count(spec.name))
                    fail(spec.pos, "unknown type '" + spec.name + "' in annotation (known types: Int, Float, Number, String, Bool, Nil, Task, Module, List<T>, Map<K, V>, function(...): R, Any)");
                if (!spec.args.empty())
                    fail(spec.pos, "type '" + spec.name + "' does not take generic arguments");
                return;
            }
            case TK::List:
                if (spec.args.size() > 1) fail(spec.pos, "List<T> takes exactly one type argument");
                for (const auto& arg : spec.args) validateTypeSpec(arg);
                return;
            case TK::Map:
                if (!spec.args.empty() && spec.args.size() != 2)
                    fail(spec.pos, "Map<K, V> takes exactly two type arguments");
                for (const auto& arg : spec.args) validateTypeSpec(arg);
                return;
            case TK::Function:
                for (const auto& arg : spec.args) validateTypeSpec(arg);
                if (spec.returnType) validateTypeSpec(*spec.returnType);
                return;
            case TK::Union:
                if (spec.args.empty()) fail(spec.pos, "empty union type");
                for (const auto& arg : spec.args) validateTypeSpec(arg);
                return;
        }
    }

    void requireAssignable(const Pos& pos, const TypeSpec& expected, const TypeSpec& actual,
                           const std::string& context) {
        if (!assignableTo(expected, actual))
            fail(pos, context + ": expected " + expected.str() + ", got " + actual.str());
    }

    // ---------- functions ----------
    void checkFuncDef(const FuncDef& fn) {
        if (fn.isAsync && fn.isThread) fail(fn.pos, "a function cannot be both 'async' and 'thread'");
        for (const auto& param : fn.params) if (param.hasTypeAnn) validateTypeSpec(param.typeAnn);
        if (fn.hasReturnTypeAnn) validateTypeSpec(fn.returnTypeAnn);
        std::set<std::string> seen;
        for (const auto& param : fn.params) {
            if (!seen.insert(param.name).second)
                fail(param.pos, "duplicate parameter '" + param.name + "'");
        }
        pushScope();
        for (const auto& param : fn.params) {
            Binding binding;
            binding.isConst = param.isConst;
            if (param.hasTypeAnn) {
                binding.hasAnn = true;
                binding.ann = param.typeAnn;
                binding.hasKnown = true;
                binding.known = param.typeAnn;
            }
            bindHere(param.name) = binding;
        }
        if (fn.variadic) {
            Binding binding;
            binding.hasKnown = true;
            binding.known = TypeSpec::listOf(TypeSpec::any());
            bindHere("...") = binding;
        }
        RetCtx ctx;
        ctx.has = fn.hasReturnTypeAnn;
        ctx.ann = fn.returnTypeAnn;
        retStack_.push_back(ctx);
        int savedLoopDepth = loopDepth_;
        loopDepth_ = 0;
        checkStmts(fn.body);
        loopDepth_ = savedLoopDepth;
        retStack_.pop_back();
        popScope();
    }

    void checkStmts(const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) checkStmt(*stmt);
    }
    void checkScoped(const std::vector<StmtPtr>& stmts) {
        pushScope();
        checkStmts(stmts);
        popScope();
    }

    void checkStmt(const Stmt& s) {
        switch (s.kind) {
            case StmtKind::Assign:
            case StmtKind::CompoundAssign:
                checkAssign(s);
                return;
            case StmtKind::Destructure:
                checkDestructure(s);
                return;
            case StmtKind::Import:
                return; // bindings pre-registered in registerGlobals
            case StmtKind::If:
                (void)checkExpr(*s.expr);
                checkScoped(s.body);
                if (!s.elseBody.empty()) checkScoped(s.elseBody);
                return;
            case StmtKind::While:
                (void)checkExpr(*s.expr);
                ++loopDepth_;
                checkScoped(s.body);
                --loopDepth_;
                return;
            case StmtKind::For:
                checkFor(s);
                return;
            case StmtKind::Return: {
                TypeSpec returned = s.expr ? checkExpr(*s.expr) : nilType();
                if (!retStack_.empty() && retStack_.back().has)
                    requireAssignable(s.pos, retStack_.back().ann, returned, "return type mismatch");
                return;
            }
            case StmtKind::Break:
                if (loopDepth_ == 0) fail(s.pos, "'break' outside a loop");
                return;
            case StmtKind::Continue:
                if (loopDepth_ == 0) fail(s.pos, "'continue' outside a loop");
                return;
            case StmtKind::ExprStmt:
                if (s.expr) (void)checkExpr(*s.expr);
                return;
            case StmtKind::Try:
                checkScoped(s.body);
                if (s.hasCatch) {
                    pushScope();
                    if (!s.catchName.empty()) {
                        Binding binding;
                        binding.hasKnown = true;
                        binding.known = TypeSpec::mapOf(stringType(), TypeSpec::any());
                        bindHere(s.catchName) = binding;
                    }
                    checkStmts(s.elseBody);
                    popScope();
                }
                if (s.hasFinally) checkScoped(s.finallyBody);
                return;
            case StmtKind::Block:
                checkScoped(s.body);
                return;
        }
    }

    void checkFor(const Stmt& s) {
        pushScope();
        if (s.numericFor) {
            (void)checkExpr(*s.expr);
            (void)checkExpr(*s.expr2);
            Binding binding;
            binding.hasKnown = true;
            binding.known = intType();
            if (!s.name.empty()) bindHere(s.name) = binding;
        } else {
            TypeSpec iter = checkExpr(*s.expr2);
            Binding keyBinding, valueBinding;
            keyBinding.hasKnown = true;
            keyBinding.known = iterationKeyType(iter);
            valueBinding.hasKnown = true;
            valueBinding.known = indexResultType(iter);
            if (!s.name.empty()) bindHere(s.name) = s.name2.empty() ? valueBinding : keyBinding;
            if (!s.name2.empty()) bindHere(s.name2) = valueBinding;
        }
        ++loopDepth_;
        checkStmts(s.body);
        --loopDepth_;
        popScope();
    }

    void checkAssign(const Stmt& s) {
        const bool compound = s.kind == StmtKind::CompoundAssign;
        if (s.hasTypeAnn) validateTypeSpec(s.typeAnn);
        TypeSpec rhsType = checkExpr(*s.expr);
        if (!s.target) return;

        if (s.target->kind == ExprKind::Ident) {
            const std::string& name = s.target->name;
            if (s.isConst) {
                if (importedNames_.count(name))
                    fail(s.pos, "cannot redeclare imported binding '" + name + "'");
                Scope& current = *scopes_.back();
                if (current.bindings.count(name))
                    fail(s.pos, "duplicate declaration of '" + name + "' in this scope");
                if (s.hasTypeAnn) requireAssignable(s.pos, s.typeAnn, rhsType, "type mismatch (const '" + name + "')");
                Binding binding;
                binding.isConst = true;
                binding.hasAnn = s.hasTypeAnn;
                binding.ann = s.typeAnn;
                if (s.hasTypeAnn) { binding.hasKnown = true; binding.known = s.typeAnn; }
                else if (!rhsType.isAny()) { binding.hasKnown = true; binding.known = rhsType; }
                current.bindings[name] = binding;
                return;
            }
            if (importedNames_.count(name))
                fail(s.pos, "cannot assign to imported binding '" + name + "'");
            Binding* found = lookup(name);
            if (found && found->isConst)
                fail(s.pos, "cannot reassign const binding '" + name + "'");
            TypeSpec effectiveAnn;
            bool hasEffectiveAnn = false;
            if (s.hasTypeAnn) { hasEffectiveAnn = true; effectiveAnn = s.typeAnn; }
            else if (found && found->hasAnn) { hasEffectiveAnn = true; effectiveAnn = found->ann; }
            TypeSpec resultType = rhsType;
            if (compound) {
                TypeSpec oldType = TypeSpec::any();
                if (found) {
                    if (found->hasAnn) oldType = found->ann;
                    else if (found->hasKnown) oldType = found->known;
                    else if (found->declaredFunc) oldType = signatureSpec(*found->declaredFunc);
                }
                std::string baseOp = s.op.size() > 1 ? s.op.substr(0, s.op.size() - 1) : s.op;
                if (baseOp == ".." && compound) baseOp = "..";
                resultType = binaryResultType(baseOp, oldType, rhsType);
            }
            if (hasEffectiveAnn)
                requireAssignable(s.pos, effectiveAnn, resultType, "type mismatch (assignment to '" + name + "')");
            Binding* target = found ? found : &bindHere(name);
            target->declaredFunc = nullptr;
            target->isBuiltin = false;
            if (hasEffectiveAnn) {
                target->hasAnn = true;
                target->ann = effectiveAnn;
                target->hasKnown = true;
                target->known = effectiveAnn;
            } else if (!resultType.isAny()) {
                target->hasKnown = true;
                target->known = resultType;
            } else {
                target->hasKnown = false;
                target->known = TypeSpec::any();
            }
            return;
        }

        // Field/index target: mutation through a root identifier.
        std::string root = rootIdentName(*s.target);
        Binding* rootBinding = root.empty() ? nullptr : lookup(root);
        if (rootBinding && rootBinding->isConst)
            fail(s.pos, "cannot mutate const value '" + root + "'");

        TypeSpec containerType = checkExpr(*s.target->a);
        TypeSpec keyType;
        if (s.target->kind == ExprKind::Index && s.target->b) keyType = checkExpr(*s.target->b);
        TypeSpec resultType = rhsType;
        if (compound) {
            std::string baseOp = s.op.size() > 1 ? s.op.substr(0, s.op.size() - 1) : s.op;
            resultType = binaryResultType(baseOp, indexResultType(containerType), rhsType);
        }
        validateContainerWrite(s, containerType, keyType, resultType,
                               rootBinding && rootBinding->hasAnn);
    }

    /* Element/key/value checks apply only to annotation-declared
       containers: inferred types describe current contents, and Piskra
       containers are heterogeneous. Provable kind errors (field assignment
       to a list/string) are always reported. */
    void validateContainerWrite(const Stmt& s, const TypeSpec& container, const TypeSpec& key,
                                const TypeSpec& value, bool declared) {
        if (s.target->kind == ExprKind::Field) {
            if (container.kind == TK::List)
                fail(s.pos, "field assignment expects a map, got List");
            if (container.isNamed("String"))
                fail(s.pos, "field assignment expects a map, got String");
            if (declared && container.kind == TK::Map && container.args.size() >= 2) {
                requireAssignable(s.pos, container.args[0], stringType(), "map key type mismatch");
                requireAssignable(s.pos, container.args[1], value, "map value type mismatch");
            }
            return;
        }
        // Index target.
        if (declared && container.kind == TK::Map && container.args.size() >= 2) {
            requireAssignable(s.pos, container.args[0], key, "map key type mismatch");
            requireAssignable(s.pos, container.args[1], value, "map value type mismatch");
            return;
        }
        if (declared && container.kind == TK::List && container.args.size() >= 1) {
            bool numericKey = key.isAny() || isNumericName(key);
            if (numericKey) requireAssignable(s.pos, container.args[0], value, "list element type mismatch");
        }
    }

    void checkDestructure(const Stmt& s) {
        TypeSpec source = checkExpr(*s.expr);
        TypeSpec elemType = indexResultType(source);
        std::set<std::string> seen;
        for (const auto& name : s.names) {
            if (name == "_") continue;
            if (!seen.insert(name).second)
                fail(s.pos, "duplicate name '" + name + "' in destructuring pattern");
        }
        for (const auto& name : s.names) {
            if (name == "_") continue;
            if (importedNames_.count(name))
                fail(s.pos, "cannot assign to imported binding '" + name + "'");
            Binding* found = lookup(name);
            if (found && found->isConst)
                fail(s.pos, "cannot reassign const binding '" + name + "'");
            if (s.isConst) {
                Scope& current = *scopes_.back();
                if (current.bindings.count(name))
                    fail(s.pos, "duplicate declaration of '" + name + "' in this scope");
                Binding binding;
                binding.isConst = true;
                if (!elemType.isAny()) { binding.hasKnown = true; binding.known = elemType; }
                current.bindings[name] = binding;
            } else if (found) {
                if (found->hasAnn) {
                    requireAssignable(s.pos, found->ann, elemType, "type mismatch (destructuring assignment to '" + name + "')");
                    found->hasKnown = true;
                    found->known = found->ann;
                } else if (!elemType.isAny()) {
                    found->hasKnown = true;
                    found->known = elemType;
                } else {
                    found->hasKnown = false;
                    found->known = TypeSpec::any();
                }
                found->declaredFunc = nullptr;
                found->isBuiltin = false;
            } else {
                Binding binding;
                if (!elemType.isAny()) { binding.hasKnown = true; binding.known = elemType; }
                bindHere(name) = binding;
            }
        }
    }

    // ---------- expressions ----------
    TypeSpec checkExpr(const Expr& e) {
        switch (e.kind) {
            case ExprKind::IntLit: return intType();
            case ExprKind::FloatLit: return floatType();
            case ExprKind::BoolLit: return boolType();
            case ExprKind::NilLit: return nilType();
            case ExprKind::StringLit: {
                for (const auto& part : e.strParts) if (part.expr) (void)checkExpr(*part.expr);
                return stringType();
            }
            case ExprKind::Ident: {
                Binding* binding = lookup(e.name);
                if (!binding) {
                    if (!suppressUndefined_ && !boundAnywhere_.count(e.name))
                        fail(e.pos, "undefined name '" + e.name + "'");
                    return TypeSpec::any();
                }
                if (binding->declaredFunc) return signatureSpec(*binding->declaredFunc);
                if (binding->hasAnn) return binding->ann;
                if (binding->hasKnown) return binding->known;
                return TypeSpec::any();
            }
            case ExprKind::Paren: return checkExpr(*e.a);
            case ExprKind::ArrayLit: {
                std::vector<TypeSpec> elems;
                for (const auto& arg : e.args) elems.push_back(checkExpr(*arg));
                return TypeSpec::listOf(unionOf(std::move(elems)));
            }
            case ExprKind::MapLit: {
                if (e.args.empty()) return TypeSpec::mapOf(TypeSpec::any(), TypeSpec::any());
                std::vector<TypeSpec> vals;
                for (const auto& arg : e.args) vals.push_back(checkExpr(*arg));
                return TypeSpec::mapOf(stringType(), unionOf(std::move(vals)));
            }
            case ExprKind::ListComp:
            case ExprKind::DictComp:
                return checkComprehension(e);
            case ExprKind::FunctionLit: {
                checkFuncDef(*e.function);
                return signatureSpec(*e.function);
            }
            case ExprKind::Field: {
                TypeSpec obj = checkExpr(*e.a);
                if (e.name == "count" &&
                    (obj.kind == TK::List || obj.kind == TK::Map || obj.isNamed("String")))
                    return intType();
                if (obj.kind == TK::Map && obj.args.size() >= 2) return obj.args[1];
                return TypeSpec::any();
            }
            case ExprKind::Index: {
                TypeSpec obj = checkExpr(*e.a);
                if (e.b) (void)checkExpr(*e.b);
                return indexResultType(obj);
            }
            case ExprKind::Unary: {
                if (e.op == "spawn" || e.op == "parallel") {
                    (void)checkExpr(*e.a);
                    return namedType("Task");
                }
                if (e.op == "await") {
                    (void)checkExpr(*e.a);
                    return TypeSpec::any();
                }
                TypeSpec operand = checkExpr(*e.a);
                if (e.op == "!" || e.op == "not") return boolType();
                if (e.op == "~") return intType();
                if (e.op == "-") return isNumericName(operand) ? operand : TypeSpec::any();
                return TypeSpec::any();
            }
            case ExprKind::Binary: {
                TypeSpec lt = checkExpr(*e.a);
                TypeSpec rt = checkExpr(*e.b);
                return binaryResultType(e.op, lt, rt);
            }
            case ExprKind::Call:
                return checkCall(e);
            case ExprKind::Range: {
                if (e.a) (void)checkExpr(*e.a);
                if (e.b) (void)checkExpr(*e.b);
                return TypeSpec::listOf(intType());
            }
        }
        return TypeSpec::any();
    }

    TypeSpec checkComprehension(const Expr& e) {
        size_t pushed = 0;
        for (const auto& clause : e.comprehension) {
            TypeSpec iter = checkExpr(*clause.iterable);
            pushScope();
            ++pushed;
            for (size_t i = 0; i < clause.targets.size(); ++i) {
                Binding binding;
                TypeSpec known;
                if (clause.targets.size() == 1) known = indexResultType(iter);
                else if (i == 0) known = iterationKeyType(iter);
                else if (i == 1) known = indexResultType(iter);
                else known = TypeSpec::any();
                if (!known.isAny()) { binding.hasKnown = true; binding.known = known; }
                bindHere(clause.targets[i]) = binding;
            }
            for (const auto& filter : clause.filters) (void)checkExpr(*filter);
        }
        TypeSpec result;
        if (e.kind == ExprKind::DictComp) {
            TypeSpec key = checkExpr(*e.a);
            TypeSpec value = checkExpr(*e.b);
            result = TypeSpec::mapOf(key, value);
        } else {
            result = TypeSpec::listOf(checkExpr(*e.a));
        }
        while (pushed-- > 0) popScope();
        return result;
    }

    TypeSpec builtinReturn(const std::string& name, const std::vector<TypeSpec>& args) {
        auto arg0 = [&]() { return args.empty() ? TypeSpec::any() : args[0]; };
        if (name == "len" || name == "int" || name == "ord" || name == "indexOf") return intType();
        if (name == "float") return floatType();
        if (name == "str" || name == "type" || name == "join" || name == "chr" ||
            name == "trim" || name == "replace" || name == "toLower" || name == "toUpper" ||
            name == "substring" || name == "repeat" || name == "input") return stringType();
        if (name == "range") return TypeSpec::listOf(intType());
        if (name == "print" || name == "puts" || name == "warn" || name == "wait" ||
            name == "clear" || name == "exit") return nilType();
        if (name == "copy" || name == "sort" || name == "reverse" || name == "slice" ||
            name == "concat" || name == "filter") return arg0();
        if (name == "globals") return TypeSpec::mapOf(stringType(), TypeSpec::any());
        if (name == "keys") return TypeSpec::listOf(iterationKeyType(arg0()));
        if (name == "values") return TypeSpec::listOf(indexResultType(arg0()));
        if (name == "split") return TypeSpec::listOf(stringType());
        if (name == "merge") {
            if (arg0().kind == TK::Map) return arg0();
            return TypeSpec::mapOf(TypeSpec::any(), TypeSpec::any());
        }
        if (name == "map") return TypeSpec::listOf(TypeSpec::any());
        if (name == "has" || name == "startsWith" || name == "endsWith" || name == "any" || name == "all")
            return boolType();
        if (name == "sum" || name == "min" || name == "max" || name == "abs" || name == "floor" ||
            name == "ceil" || name == "round" || name == "sqrt" || name == "pow") return numberType();
        if (name == "memoryStats") return TypeSpec::mapOf(stringType(), intType());
        return TypeSpec::any();
    }

    void requireNotConstRoot(const Expr& expr, const Pos& pos, const std::string& context) {
        std::string root = rootIdentName(expr);
        if (root.empty()) return;
        Binding* binding = lookup(root);
        if (binding && binding->isConst)
            fail(pos, "cannot mutate const value '" + root + "' (" + context + ")");
    }

    TypeSpec checkCall(const Expr& e) {
        std::vector<TypeSpec> argTypes;
        for (const auto& arg : e.args) argTypes.push_back(checkExpr(*arg));

        if (e.a && e.a->kind == ExprKind::Field) {
            TypeSpec recv = checkExpr(*e.a->a);
            const std::string& field = e.a->name;
            if (isMutatingField(field)) requireNotConstRoot(*e.a->a, e.pos, "method '" + field + "'");
            else if (extensionNames_.count(field) && field != "copy")
                requireNotConstRoot(*e.a->a, e.pos, "extension method '" + field + "'");
            if (field == "copy" || isMutatingField(field)) return recv;
            return TypeSpec::any();
        }
        if (e.a) {
            (void)checkExpr(*e.a);
            return TypeSpec::any();
        }
        if (e.name.empty()) return TypeSpec::any();

        Binding* binding = lookup(e.name);
        if (!binding) {
            if (!suppressUndefined_ && !boundAnywhere_.count(e.name))
                fail(e.pos, "undefined name '" + e.name + "'");
            return TypeSpec::any();
        }

        if ((e.name == "push" || e.name == "pop" || e.name == "delete") && !e.args.empty())
            requireNotConstRoot(*e.args[0], e.pos, "builtin '" + e.name + "'");

        if (binding->declaredFunc) {
            const FuncDef* fn = binding->declaredFunc;
            const auto& marksIt = mutatedParams_.find(fn);
            size_t shared = std::min(argTypes.size(), fn->params.size());
            for (size_t i = 0; i < shared; ++i) {
                if (marksIt != mutatedParams_.end() && marksIt->second[i])
                    requireNotConstRoot(*e.args[i], e.pos,
                        "'" + e.name + "' mutates parameter '" + fn->params[i].name + "'");
                if (fn->params[i].hasTypeAnn)
                    requireAssignable(e.args[i]->pos, fn->params[i].typeAnn, argTypes[i],
                                      "argument " + std::to_string(i + 1) + " to '" + e.name + "'");
            }
            if (fn->isAsync || fn->isThread) return namedType("Task");
            if (fn->hasReturnTypeAnn) return fn->returnTypeAnn;
            return TypeSpec::any();
        }

        if (binding->hasAnn && binding->ann.kind == TK::Function && !binding->ann.bareFunction) {
            const TypeSpec& spec = binding->ann;
            if (!spec.variadic && argTypes.size() != spec.args.size())
                fail(e.pos, "'" + e.name + "' expects " + std::to_string(spec.args.size()) +
                            " argument(s), got " + std::to_string(argTypes.size()));
            size_t shared = std::min(argTypes.size(), spec.args.size());
            for (size_t i = 0; i < shared; ++i)
                requireAssignable(e.args[i]->pos, spec.args[i], argTypes[i],
                                  "argument " + std::to_string(i + 1) + " to '" + e.name + "'");
            if (spec.returnType) return *spec.returnType;
            return TypeSpec::any();
        }

        if (binding->isBuiltin) {
            if (e.name == "range" && (argTypes.size() < 1 || argTypes.size() > 3))
                fail(e.pos, "'range' expects one to three arguments, got " + std::to_string(argTypes.size()));
            return builtinReturn(e.name, argTypes);
        }

        if (binding->hasKnown && binding->known.kind == TK::Function &&
            binding->known.returnType)
            return *binding->known.returnType;
        (void)binding;
        return TypeSpec::any();
    }
};

} // namespace

void checkProgram(Program& prog) {
    Checker checker(prog);
    checker.run();
}

} // namespace piskra
