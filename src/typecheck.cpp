#include "typecheck.h"
#include "util.h"
#include <algorithm>
#include <functional>
#include <set>

namespace piskra {

// ---------- Type helpers ----------
std::string Type::name() const {
    switch (cls) {
        case TC::Int: return "Int";
        case TC::Float: return "Float";
        case TC::Bool: return "Bool";
        case TC::String: return "String";
        case TC::Void: return "void";
        case TC::Array: return "Array<" + (elem ? elem->name() : "?") + ">";
        case TC::Struct: return structName;
        case TC::Function: {
            if (!signature) return "Function";
            std::string out = "Function(";
            for (size_t i = 0; i < signature->params.size(); ++i) {
                if (i) out += ", ";
                out += signature->params[i].name();
            }
            return out + ") -> " + signature->result.name();
        }
    }
    return "?";
}

bool Type::operator==(const Type& o) const {
    if (cls != o.cls || structName != o.structName) return false;
    if (cls == TC::Array) {
        if ((elem == nullptr) != (o.elem == nullptr)) return false;
        return !elem || *elem == *o.elem;
    }
    if (cls == TC::Function) {
        if ((signature == nullptr) != (o.signature == nullptr)) return false;
        if (!signature) return true;
        if (signature->params.size() != o.signature->params.size() || !(signature->result == o.signature->result)) return false;
        for (size_t i = 0; i < signature->params.size(); ++i)
            if (!(signature->params[i] == o.signature->params[i])) return false;
    }
    return true;
}

static Type mkInt() { Type t; t.cls = TC::Int; return t; }
static Type mkFloat() { Type t; t.cls = TC::Float; return t; }
static Type mkBool() { Type t; t.cls = TC::Bool; return t; }
static Type mkString() { Type t; t.cls = TC::String; return t; }
static Type mkVoid() { Type t; t.cls = TC::Void; return t; }

static bool isBuiltinName(const std::string& n) {
    return n == "print" || n == "puts" || n == "len" || n == "push" ||
           n == "pop" || n == "str" || n == "int" || n == "float";
}

// ---------- TypeChecker ----------
TypeChecker::TypeChecker(Program& program) : prog_(program) {}

const StructDef* TypeChecker::findStruct(const std::string& name) const {
    for (const auto& s : prog_.structs)
        if (s.name == name) return &s;
    return nullptr;
}

const FuncDef* TypeChecker::findFunc(const std::string& name) const {
    for (const auto& f : prog_.funcs)
        if (f.name == name) return &f;
    return nullptr;
}

bool TypeChecker::isBuiltin(const std::string& name) const {
    return isBuiltinName(name);
}

Type TypeChecker::resolveTypeAnn(const std::string& ann, Pos pos) const {
    auto fail = [&](const std::string& m) -> Type {
        throw CompileError(m, pos);
    };
    if (ann.rfind("Array<", 0) == 0 && ann.size() > 6 && ann.back() == '>') {
        std::string innerAnn = ann.substr(6, ann.size() - 7);
        if (innerAnn.empty()) fail("empty element type in '" + ann + "'");
        Type elemTy = resolveTypeAnn(innerAnn, pos);
        if (elemTy.cls == TC::Array) return fail("nested arrays are not supported");
        if (elemTy.cls == TC::Struct) return fail("arrays of structs are not supported");
        if (elemTy.cls == TC::Void) return fail("invalid array element type '" + innerAnn + "'");
        Type t; t.cls = TC::Array; t.elem = std::make_shared<Type>(elemTy);
        return t;
    }
    if (ann == "Int") return mkInt();
    if (ann == "Float") return mkFloat();
    if (ann == "Bool") return mkBool();
    if (ann == "String") return mkString();
    if (findStruct(ann)) {
        Type t; t.cls = TC::Struct; t.structName = ann; return t;
    }
    return fail("unknown type '" + ann + "'");
}

Type TypeChecker::unifyArithmetic(const Type& a, const Type& b, const std::string& op, Pos pos) const {
    if (a.cls == TC::Int && b.cls == TC::Int) return mkInt();
    if (a.cls == TC::Float && b.cls == TC::Float) return mkFloat();
    if (a.cls == TC::Int && b.cls == TC::Float) return mkFloat();
    if (a.cls == TC::Float && b.cls == TC::Int) return mkFloat();
    throw CompileError("operands of '" + op + "' must be Int and Float (got " + a.name() + " and " + b.name() + ")", pos);
}

TypeChecker::Symbol* TypeChecker::lookup(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
        for (auto& s : it->symbols)
            if (s.name == name) return &s;
    return nullptr;
}

TypeChecker::TypeChecker::TypeChecker::Symbol* TypeChecker::lookupGuard(const std::string& name, Pos pos) {
    auto* s = lookup(name);
    if (!s) throw CompileError("undefined variable '" + name + "'", pos);
    return s;
}

// ---------- expression inference ----------
Type TypeChecker::infer(Expr& e) {
    switch (e.kind) {
        case ExprKind::IntLit: e.type = mkInt(); return e.type;
        case ExprKind::FloatLit: e.type = mkFloat(); return e.type;
        case ExprKind::BoolLit: e.type = mkBool(); return e.type;

        case ExprKind::StringLit:
            for (const auto& part : e.strParts)
                if (part.expr) infer(*part.expr);
            e.type = mkString();
            return e.type;

        case ExprKind::Ident: {
            if (auto* sym = lookup(e.name)) {
                e.type = sym->type;
                return e.type;
            }
            if (const FuncDef* fn = findFunc(e.name)) {
                Type t; t.cls = TC::Function;
                t.signature = std::make_shared<FunctionSig>();
                auto params = resolvedParamTypes.find(fn->name);
                for (size_t i = 0; i < fn->params.size(); ++i) {
                    if (params != resolvedParamTypes.end() && i < params->second.size())
                        t.signature->params.push_back(params->second[i]);
                    else if (!fn->params[i].typeAnn.empty())
                        t.signature->params.push_back(resolveTypeAnn(fn->params[i].typeAnn, fn->params[i].pos));
                    else
                        throw CompileError("cannot take function value '" + fn->name + "' before its parameter types are inferred", e.pos);
                }
                auto ret = resolvedReturnTypes.find(fn->name);
                if (ret != resolvedReturnTypes.end()) t.signature->result = ret->second;
                else if (!fn->returnTypeAnn.empty()) t.signature->result = resolveTypeAnn(fn->returnTypeAnn, fn->pos);
                else throw CompileError("cannot take function value '" + fn->name + "' before its return type is inferred", e.pos);
                e.type = t;
                return e.type;
            }
            throw CompileError("undefined variable '" + e.name + "'", e.pos);
        }

        case ExprKind::Paren:
            e.type = infer(*e.a);
            return e.type;

        case ExprKind::ArrayLit: {
            Type elemTy; bool any = false;
            for (auto& arg : e.args) {
                Type t = infer(*arg);
                if (!any) { elemTy = t; any = true; continue; }
                if (t == elemTy) continue;
                if (t.cls == TC::Float && elemTy.cls == TC::Int) elemTy = mkFloat();
                else if (t.cls == TC::Int && elemTy.cls == TC::Float) elemTy = mkFloat();
                else
                    throw CompileError("array element types must match (got " + elemTy.name() + " and " + t.name() + ")", e.pos);
            }
            if (!any)
                throw CompileError("empty array literal: provide at least one element", e.pos);
            if (elemTy.cls == TC::Struct || elemTy.cls == TC::Array || elemTy.cls == TC::Void)
                throw CompileError("unsupported array element type: " + elemTy.name() + " (use Int, Float, Bool or String)", e.pos);
            e.type.cls = TC::Array;
            e.type.elem = std::make_unique<Type>(elemTy);
            return e.type;
        }

        case ExprKind::StructLit: {
            const StructDef* sd = findStruct(e.name);
            if (!sd) throw CompileError("unknown struct '" + e.name + "'", e.pos);
            // check each provided field
            std::vector<std::string> seen;
            for (size_t i = 0; i < e.fieldNames.size(); i++) {
                const std::string& fname = e.fieldNames[i];
                auto found = std::find(seen.begin(), seen.end(), fname);
                if (found != seen.end())
                    throw CompileError("duplicate field '" + fname + "' in struct literal " + e.name, e.pos);
                seen.push_back(fname);
                const StructField* fdef = nullptr;
                for (const auto& f : sd->fields) if (f.name == fname) fdef = &f;
                if (!fdef)
                    throw CompileError("struct " + e.name + " has no field '" + fname + "'", e.pos);
                Type vt = infer(*e.args[i]);
                Type ann = resolveTypeAnn(fdef->typeAnn, e.pos);
                if (vt == ann) { /* ok */ }
                else if (ann.cls == TC::Float && vt.cls == TC::Int) { /* Int literal promoted */ }
                else
                    throw CompileError("field '" + fname + "' in struct " + e.name + " expects " + ann.name() + " but got " + vt.name(), e.pos);
            }
            for (const auto& fdef : sd->fields) {
                if (std::find(seen.begin(), seen.end(), fdef.name) == seen.end())
                    throw CompileError("missing required field '" + fdef.name + "' in struct literal " + e.name, e.pos);
            }
            e.type.cls = TC::Struct; e.type.structName = e.name;
            return e.type;
        }

        case ExprKind::Binary: {
            Type a = infer(*e.a);
            Type b = infer(*e.b);
            const std::string& op = e.op;
            if (op == "==" || op == "!=") {
                if (a == b) e.type = mkBool();
                else if (a.cls == TC::Int && b.cls == TC::Float) e.type = mkBool();
                else if (a.cls == TC::Float && b.cls == TC::Int) e.type = mkBool();
                else
                    throw CompileError("cannot compare '" + op + "' between " + a.name() + " and " + b.name(), e.pos);
            } else if (op == "<" || op == "<=" || op == ">" || op == ">=") {
                if (a == b) e.type = mkBool();
                else if (a.cls == TC::Int && b.cls == TC::Float) e.type = mkBool();
                else if (a.cls == TC::Float && b.cls == TC::Int) e.type = mkBool();
                else
                    throw CompileError("operands of '" + op + "' must be Int and Float (got " + a.name() + " and " + b.name() + ")", e.pos);
            } else if (op == "+") {
                if (a.cls == TC::String || b.cls == TC::String) {
                    e.type = mkString();
                } else {
                    e.type = unifyArithmetic(a, b, op, e.pos);
                }
            } else if (op == "-" || op == "*" || op == "/" || op == "%") {
                if (op == "%") {
                    if (a.cls != TC::Int || b.cls != TC::Int)
                        throw CompileError("operands of '%' must be Int (got " + a.name() + " and " + b.name() + ")", e.pos);
                    e.type = mkInt();
                } else {
                    e.type = unifyArithmetic(a, b, op, e.pos);
                }
            } else if (op == "&&" || op == "||") {
                if (a.cls != TC::Bool || b.cls != TC::Bool)
                    throw CompileError("operands of '" + op + "' must be Bool (got " + a.name() + " and " + b.name() + ")", e.pos);
                e.type = mkBool();
            } else if (op == "&" || op == "|" || op == "^") {
                if (a.cls != TC::Int || b.cls != TC::Int)
                    throw CompileError("operands of '" + op + "' must be Int", e.pos);
                e.type = mkInt();
            } else if (op == "<<" || op == ">>") {
                if (a.cls != TC::Int || b.cls != TC::Int)
                    throw CompileError("operands of '" + op + "' must be Int", e.pos);
                e.type = mkInt();
            } else {
                throw CompileError("unknown binary operator '" + op + "'", e.pos);
            }
            return e.type;
        }

        case ExprKind::Unary: {
            Type a = infer(*e.a);
            if (e.op == "!") {
                if (a.cls != TC::Bool)
                    throw CompileError("operand of '!' must be Bool (got " + a.name() + ")", e.pos);
                e.type = mkBool();
            } else if (e.op == "-") {
                if (a.cls != TC::Int && a.cls != TC::Float)
                    throw CompileError("operand of '-' must be Int or Float (got " + a.name() + ")", e.pos);
                e.type = a;
            } else if (e.op == "~") {
                if (a.cls != TC::Int)
                    throw CompileError("operand of '~' must be Int (got " + a.name() + ")", e.pos);
                e.type = mkInt();
            } else {
                throw CompileError("unknown unary operator '" + e.op + "'", e.pos);
            }
            return e.type;
        }

        case ExprKind::Call: {
            // builtins
            if (isBuiltinName(e.name)) {
                if (e.name == "print" || e.name == "puts") {
                    if (e.args.size() != 1)
                        throw CompileError(e.name + ": expected 1 argument, got " + std::to_string(e.args.size()), e.pos);
                    Type t = infer(*e.args[0]);
                    if (t.cls == TC::Void) throw CompileError(e.name + ": cannot print a void value", e.pos);
                    e.type = mkVoid();
                    return e.type;
                }
                if (e.name == "len") {
                    if (e.args.size() != 1) throw CompileError("len: expected 1 argument", e.pos);
                    Type t = infer(*e.args[0]);
                    if (t.cls != TC::String && t.cls != TC::Array)
                        throw CompileError("len: expected String or Array (got " + t.name() + ")", e.pos);
                    e.type = mkInt();
                    return e.type;
                }
                if (e.name == "push") {
                    if (e.args.size() != 2) throw CompileError("push: expected 2 arguments", e.pos);
                    Type arrTy = infer(*e.args[0]);
                    if (arrTy.cls != TC::Array) throw CompileError("push: expected Array as first argument (got " + arrTy.name() + ")", e.pos);
                    Type elemTy = infer(*e.args[1]);
                    if (!(*arrTy.elem == elemTy)) {
                        // allow Int literal into Float array
                        if (!(elemTy.cls == TC::Int && arrTy.elem->cls == TC::Float))
                            throw CompileError("push: element type " + elemTy.name() + " does not match array element type " + arrTy.elem->name(), e.pos);
                    }
                    e.type = mkVoid();
                    return e.type;
                }
                if (e.name == "pop") {
                    if (e.args.size() != 1) throw CompileError("pop: expected 1 argument", e.pos);
                    Type arrTy = infer(*e.args[0]);
                    if (arrTy.cls != TC::Array) throw CompileError("pop: expected Array (got " + arrTy.name() + ")", e.pos);
                    e.type = *arrTy.elem;
                    return e.type;
                }
                if (e.name == "str") {
                    if (e.args.size() != 1) throw CompileError("str: expected 1 argument", e.pos);
                    Type t = infer(*e.args[0]);
                    if (t.cls == TC::Void) throw CompileError("str: cannot stringify a void value", e.pos);
                    e.type = mkString();
                    return e.type;
                }
                if (e.name == "int") {
                    if (e.args.size() != 1) throw CompileError("int: expected 1 argument", e.pos);
                    Type t = infer(*e.args[0]);
                    if (t.cls != TC::Int && t.cls != TC::Float && t.cls != TC::Bool && t.cls != TC::String)
                        throw CompileError("int: expected Int, Float, Bool or String (got " + t.name() + ")", e.pos);
                    e.type = mkInt();
                    return e.type;
                }
                if (e.name == "float") {
                    if (e.args.size() != 1) throw CompileError("float: expected 1 argument", e.pos);
                    Type t = infer(*e.args[0]);
                    if (t.cls != TC::Int && t.cls != TC::Float && t.cls != TC::Bool && t.cls != TC::String)
                        throw CompileError("float: expected Int, Float, Bool or String (got " + t.name() + ")", e.pos);
                    e.type = mkFloat();
                    return e.type;
                }
                // unknown builtin — unreachable
                throw CompileError("unknown builtin '" + e.name + "'", e.pos);
            }
            // Calling a function stored in a local/parameter is statically
            // checked against its inferred signature, then emitted as an
            // indirect native call.
            if (auto* callee = lookup(e.name)) {
                if (callee->type.cls != TC::Function || !callee->type.signature)
                    throw CompileError("value '" + e.name + "' is not callable", e.pos);
                const auto& sig = *callee->type.signature;
                if (sig.params.size() != e.args.size())
                    throw CompileError("function value '" + e.name + "' expects " + std::to_string(sig.params.size()) +
                                       " argument(s), got " + std::to_string(e.args.size()), e.pos);
                for (size_t i = 0; i < e.args.size(); ++i) {
                    Type argTy = infer(*e.args[i]);
                    if (sig.params[i] != argTy && !(sig.params[i].cls == TC::Float && argTy.cls == TC::Int))
                        throw CompileError("argument " + std::to_string(i + 1) + " of function value '" + e.name +
                                           "' expects " + sig.params[i].name() + " but got " + argTy.name(), e.pos);
                }
                e.type = sig.result;
                return e.type;
            }
            // user-defined function
            const FuncDef* fn = findFunc(e.name);
            if (!fn) throw CompileError("unknown function '" + e.name + "'", e.pos);
            if (fn->params.size() != e.args.size())
                throw CompileError(
                    "function '" + e.name + "' expects " + std::to_string(fn->params.size()) +
                    " argument(s), got " + std::to_string(e.args.size()), e.pos);
            for (size_t i = 0; i < fn->params.size(); i++) {
                Type argTy = infer(*e.args[i]);
                auto resolved = resolvedParamTypes.find(fn->name);
                Type paramTy = (resolved != resolvedParamTypes.end() && i < resolved->second.size())
                    ? resolved->second[i] : resolveTypeAnn(fn->params[i].typeAnn, fn->params[i].pos);
                if (paramTy == argTy) continue;
                if (paramTy.cls == TC::Float && argTy.cls == TC::Int) continue;  // promotion
                throw CompileError(
                    "argument " + std::to_string(i + 1) + " of '" + e.name + "' expects " + paramTy.name() +
                    " but got " + argTy.name(), e.pos);
            }
            e.type = annotatedReturnType(*fn);
            return e.type;
        }

        case ExprKind::Field: {
            Type baseTy = infer(*e.a);
            if (baseTy.cls != TC::Struct)
                throw CompileError("field access on non-struct value of type " + baseTy.name(), e.pos);
            const StructDef* sd = findStruct(baseTy.structName);
            if (!sd) throw CompileError("unknown struct " + baseTy.structName, e.pos);
            const StructField* fdef = nullptr;
            for (const auto& f : sd->fields) if (f.name == e.name) fdef = &f;
            if (!fdef) throw CompileError("struct " + baseTy.structName + " has no field '" + e.name + "'", e.pos);
            e.type = resolveTypeAnn(fdef->typeAnn, e.pos);
            return e.type;
        }

        case ExprKind::Index: {
            Type baseTy = infer(*e.a);
            Type idxTy = infer(*e.b);
            if (baseTy.cls != TC::Array)
                throw CompileError("index access on non-Array value of type " + baseTy.name(), e.pos);
            if (idxTy.cls != TC::Int)
                throw CompileError("array index must be Int (got " + idxTy.name() + ")", e.pos);
            e.type = *baseTy.elem;
            return e.type;
        }

        default:
            throw CompileError("unsupported expression kind", e.pos);
    }
}

Type TypeChecker::annotatedReturnType(const FuncDef& fn) {
    if (!fn.returnTypeAnn.empty()) return resolveTypeAnn(fn.returnTypeAnn, fn.pos);
    // Prefer the result already inferred while checking the function body.
    // Re-inferring a callee's return expression in the caller's scope would
    // incorrectly resolve the callee's local names against the caller.
    auto known = resolvedReturnTypes.find(fn.name);
    if (known != resolvedReturnTypes.end()) return known->second;
    if (curFunc_ && curFunc_->name == fn.name)
        return resolvedReturnTypes[fn.name];   // may be missing — use empty
    // legacy: compute from return exprs via the type of their expressions
    Type rt; bool anyReturn = false;
    for (const auto& s : fn.body) {
        if (s->kind == StmtKind::Return && s->expr) {
            // infer return expr type without re-running full check — cheap direct inference
            Type t = infer(*s->expr);
            if (!anyReturn) { rt = t; anyReturn = true; }
            else if (rt != t) throw CompileError("inconsistent return types in function '" + fn.name + "'", fn.pos);
        }
    }
    return anyReturn ? rt : mkVoid();
}

Type TypeChecker::inferTarget(const Expr& target) {
    if (target.kind == ExprKind::Ident) {
        auto* sym = lookupGuard(target.name, target.pos);
        return sym->type;
    }
    if (target.kind == ExprKind::Field) {
        auto* baseSym = lookupGuard(target.a->name, target.pos);
        if (baseSym->type.cls != TC::Struct)
            throw CompileError("field access on non-struct variable", target.pos);
        const StructDef* sd = findStruct(baseSym->type.structName);
        for (const auto& f : sd->fields) if (f.name == target.name) return resolveTypeAnn(f.typeAnn, target.pos);
        throw CompileError("struct " + baseSym->type.structName + " has no field '" + target.name + "'", target.pos);
    }
    if (target.kind == ExprKind::Index) {
        auto* baseSym = lookupGuard(target.a->name, target.pos);
        if (baseSym->type.cls != TC::Array)
            throw CompileError("indexing non-Array variable '" + baseSym->name + "'", target.pos);
        return *baseSym->type.elem;
    }
    throw CompileError("invalid assignment target", target.pos);
}

// ---------- statements ----------
void TypeChecker::checkStmts(const FuncDef* fn, std::vector<StmtPtr>& stmts) {
    for (auto& s : stmts) {
        switch (s->kind) {
            case StmtKind::Let:
            case StmtKind::Var: {
                Type t = infer(*s->expr);
                if (!s->typeAnn.empty()) {
                    Type ann = resolveTypeAnn(s->typeAnn, s->pos);
                    if (ann == t) { /* ok */ }
                    else if (ann.cls == TC::Float && t.cls == TC::Int) { t = ann; }
                    else throw CompileError("annotation mismatch: declared '" + ann.name() + "' but initializer is " + t.name(), s->pos);
                }
                scopes_.back().symbols.push_back({s->name, t, s->kind == StmtKind::Var, s->pos});
                break;
            }
            case StmtKind::Assign: {
                Type vt = infer(*s->expr);
                // Lua-like first assignment: `score = 10` declares a mutable
                // local when no binding exists yet. Existing bindings remain
                // statically typed and are checked as usual.
                if (s->target->kind == ExprKind::Ident && !lookup(s->target->name)) {
                    scopes_.back().symbols.push_back({s->target->name, vt, true, s->pos});
                    break;
                }
                Type want = inferTarget(*s->target);
                // mutation checks
                if (s->target->kind == ExprKind::Ident) {
                    auto* sym = lookupGuard(s->target->name, s->pos);
                    if (!sym->assignable)
                        throw CompileError("cannot assign to imassignable let '" + s->target->name + "'", s->pos);
                } else if (s->target->kind == ExprKind::Field || s->target->kind == ExprKind::Index) {
                    // base must be an identifier (verified in inferTarget)
                    (void)0;
                }
                if (want == vt) { /* ok */ }
                else if (want.cls == TC::Float && vt.cls == TC::Int) { /* promotion */ }
                else throw CompileError("type mismatch on assignment: '" + s->target->name + "' expects " + want.name() + " but value is " + vt.name(), s->pos);
                break;
            }
            case StmtKind::CompoundAssign: {
                Type want = inferTarget(*s->target);
                Type vt = infer(*s->expr);
                if (s->target->kind == ExprKind::Ident) {
                    auto* sym = lookupGuard(s->target->name, s->pos);
                    if (!sym->assignable)
                        throw CompileError("cannot assign to imassignable let '" + s->target->name + "'", s->pos);
                }
                std::string op = s->op.substr(0, s->op.size() - 1);  // "+=" -> "+"
                if (op == "+") {
                    if (want.cls == TC::String) {
                        if (vt.cls == TC::String || vt.cls == TC::Int || vt.cls == TC::Float || vt.cls == TC::Bool) { /* fine */ }
                        else throw CompileError("invalid string concatenation operand " + vt.name(), s->pos);
                    } else {
                        unifyArithmetic(want, vt, s->op, s->pos);
                    }
                } else if (op == "%") {
                    if (want.cls != TC::Int || vt.cls != TC::Int)
                        throw CompileError("operands of '%=' must be Int", s->pos);
                } else {
                    unifyArithmetic(want, vt, s->op, s->pos);
                }
                break;
            }
            case StmtKind::If: {
                Type cond = infer(*s->expr);
                if (cond.cls != TC::Bool)
                    throw CompileError("if condition must be Bool (got " + cond.name() + ")", s->pos);
                scopes_.push_back(Scope{});
                checkStmts(fn, s->body);
                scopes_.pop_back();
                if (!s->elseBody.empty()) {
                    scopes_.push_back(Scope{});
                    checkStmts(fn, s->elseBody);
                    scopes_.pop_back();
                }
                break;
            }
            case StmtKind::While: {
                Type cond = infer(*s->expr);
                if (cond.cls != TC::Bool)
                    throw CompileError("while condition must be Bool (got " + cond.name() + ")", s->pos);
                scopes_.push_back(Scope{});
                checkStmts(fn, s->body);
                scopes_.pop_back();
                break;
            }
            case StmtKind::For: {
                scopes_.push_back(Scope{});
                Type elemTy;
                if (s->numericFor) {
                    Type fromTy = infer(*s->expr);
                    Type toTy = infer(*s->expr2);
                    if (fromTy.cls != TC::Int || toTy.cls != TC::Int)
                        throw CompileError("numeric for bounds must be Int", s->pos);
                    elemTy = mkInt();
                } else {
                    Type itTy = infer(*s->expr2);
                    if (itTy.cls != TC::Array)
                        throw CompileError("for-in requires an Array (got " + itTy.name() + ")", s->pos);
                    elemTy = *itTy.elem;
                }
                if (s->name != "_")
                    scopes_.back().symbols.push_back({s->name, elemTy, false, s->pos});
                checkStmts(fn, s->body);
                scopes_.pop_back();
                break;
            }
            case StmtKind::Return: {
                if (!s->expr) {
                    if (!fn->returnTypeAnn.empty()) {
                        Type rt = resolveTypeAnn(fn->returnTypeAnn, s->pos);
                        if (!rt.isVoid())
                            throw CompileError("function '" + fn->name + "' is expected to return " + rt.name() + " — missing a return value", s->pos);
                    } else {
                        auto it = resolvedReturnTypes.find(fn->name);
                        if (it != resolvedReturnTypes.end() && !it->second.isVoid())
                            throw CompileError("function '" + fn->name + "' must return a value consistently", s->pos);
                        resolvedReturnTypes[fn->name] = mkVoid();
                    }
                    break;
                }
                Type t = infer(*s->expr);
                Type rt;
                if (fn->returnTypeAnn.empty()) {
                    auto it = resolvedReturnTypes.find(fn->name);
                    if (it == resolvedReturnTypes.end()) {
                        resolvedReturnTypes[fn->name] = t;
                        rt = t;
                    } else {
                        rt = it->second;
                    }
                } else {
                    rt = resolveTypeAnn(fn->returnTypeAnn, s->pos);
                }
                if (rt.isVoid())
                    throw CompileError("void function '" + fn->name + "' cannot return a value", s->pos);
                if (rt != t && !(rt.cls == TC::Float && t.cls == TC::Int))
                    throw CompileError("return type mismatch: function '" + fn->name + "' should return " + rt.name() + " but returns " + t.name(), s->pos);
                if (fn->returnTypeAnn.empty() && rt != t)
                    throw CompileError("inconsistent return types in function '" + fn->name + "'", s->pos);
                break;
            }
            case StmtKind::Break:
            case StmtKind::Continue:
                break;
            case StmtKind::ExprStmt:
                infer(*s->expr);
                break;
            case StmtKind::Block:
                checkStmts(fn, s->body);
                break;
            default:
                throw CompileError("unsupported statement", s->pos);
        }
    }
}

// Infer simple call-site types for unannotated function parameters. This is a
// compile-time-only convenience: generated functions still use concrete native
// QBE signatures, rather than carrying dynamic tags at runtime.
static std::string surfaceType(const Expr& e) {
    switch (e.kind) {
        case ExprKind::IntLit: return "Int";
        case ExprKind::FloatLit: return "Float";
        case ExprKind::BoolLit: return "Bool";
        case ExprKind::StringLit: return "String";
        case ExprKind::StructLit: return e.name;
        case ExprKind::Paren: return surfaceType(*e.a);
        case ExprKind::ArrayLit: {
            if (e.args.empty()) return "";
            std::string el = surfaceType(*e.args.front());
            if (el.empty()) return "";
            for (size_t i = 1; i < e.args.size(); ++i) {
                std::string next = surfaceType(*e.args[i]);
                if (next != el && (next == "Int" || next == "Float") && (el == "Int" || el == "Float")) el = "Float";
                else if (next != el) return "";
            }
            return "Array<" + el + ">";
        }
        case ExprKind::Unary:
            return e.op == "!" ? "Bool" : surfaceType(*e.a);
        case ExprKind::Binary: {
            if (e.op == "==" || e.op == "!=" || e.op == "<" || e.op == "<=" ||
                e.op == ">" || e.op == ">=" || e.op == "&&" || e.op == "||") return "Bool";
            std::string a = surfaceType(*e.a), b = surfaceType(*e.b);
            if (e.op == "+" && (a == "String" || b == "String")) return "String";
            if ((a == "Int" || a == "Float") && (b == "Int" || b == "Float"))
                return a == "Float" || b == "Float" ? "Float" : "Int";
            return "";
        }
        default: return "";
    }
}

static void scanCallsExpr(const Expr& e, const std::function<void(const Expr&)>& visit) {
    if (e.kind == ExprKind::Call) visit(e);
    if (e.a) scanCallsExpr(*e.a, visit);
    if (e.b) scanCallsExpr(*e.b, visit);
    for (const auto& arg : e.args) scanCallsExpr(*arg, visit);
    for (const auto& part : e.strParts) if (part.expr) scanCallsExpr(*part.expr, visit);
}

static std::string surfaceTypeIn(const Expr& e, const std::map<std::string, std::string>& env) {
    if (e.kind == ExprKind::Ident) {
        auto it = env.find(e.name);
        return it == env.end() ? "" : it->second;
    }
    if (e.kind == ExprKind::Paren) return surfaceTypeIn(*e.a, env);
    if (e.kind == ExprKind::Unary) return e.op == "!" ? "Bool" : surfaceTypeIn(*e.a, env);
    if (e.kind == ExprKind::ArrayLit) {
        if (e.args.empty()) return "";
        std::string el = surfaceTypeIn(*e.args.front(), env);
        if (el.empty()) return "";
        for (size_t i = 1; i < e.args.size(); ++i) {
            std::string next = surfaceTypeIn(*e.args[i], env);
            if (next != el && (next == "Int" || next == "Float") && (el == "Int" || el == "Float")) el = "Float";
            else if (next != el) return "";
        }
        return "Array<" + el + ">";
    }
    if (e.kind == ExprKind::Binary) {
        if (e.op == "==" || e.op == "!=" || e.op == "<" || e.op == "<=" || e.op == ">" || e.op == ">=" || e.op == "&&" || e.op == "||") return "Bool";
        std::string a = surfaceTypeIn(*e.a, env), b = surfaceTypeIn(*e.b, env);
        if (e.op == "+" && (a == "String" || b == "String")) return "String";
        if ((a == "Int" || a == "Float") && (b == "Int" || b == "Float")) return a == "Float" || b == "Float" ? "Float" : "Int";
        return "";
    }
    return surfaceType(e);
}

static std::string surfaceCallType(const Expr& e, const std::map<std::string, std::string>& env,
                                   const std::set<std::string>& functionNames) {
    if (e.kind == ExprKind::Ident) {
        auto it = env.find(e.name);
        if (it != env.end()) return it->second;
        if (functionNames.count(e.name)) return "@fn:" + e.name;
    }
    return surfaceTypeIn(e, env);
}

static void scanCallsExprIn(const Expr& e, const std::map<std::string, std::string>& env,
                            const std::function<void(const Expr&, const std::map<std::string, std::string>&)>& visit) {
    if (e.kind == ExprKind::Call) visit(e, env);
    if (e.a) scanCallsExprIn(*e.a, env, visit);
    if (e.b) scanCallsExprIn(*e.b, env, visit);
    for (const auto& arg : e.args) scanCallsExprIn(*arg, env, visit);
    for (const auto& part : e.strParts) if (part.expr) scanCallsExprIn(*part.expr, env, visit);
}

static void scanCallsStmtsIn(const std::vector<StmtPtr>& stmts, std::map<std::string, std::string> env,
                             const std::set<std::string>& functionNames,
                             const std::function<void(const Expr&, const std::map<std::string, std::string>&)>& visit) {
    for (const auto& s : stmts) {
        if (s->expr) scanCallsExprIn(*s->expr, env, visit);
        if (s->expr2) scanCallsExprIn(*s->expr2, env, visit);
        if (s->target) scanCallsExprIn(*s->target, env, visit);
        auto inferredBinding = [&](const Expr& value) {
            if (value.kind == ExprKind::Ident) {
                auto known = env.find(value.name);
                if (known != env.end()) return known->second;
                if (functionNames.count(value.name)) return "@fn:" + value.name;
            }
            return surfaceTypeIn(value, env);
        };
        if (s->kind == StmtKind::Let || s->kind == StmtKind::Var)
            env[s->name] = inferredBinding(*s->expr);
        else if ((s->kind == StmtKind::Assign || s->kind == StmtKind::CompoundAssign) && s->target && s->target->kind == ExprKind::Ident)
            env[s->target->name] = inferredBinding(*s->expr);
        if (!s->body.empty()) {
            auto bodyEnv = env;
            if (s->kind == StmtKind::For) {
                if (s->numericFor) bodyEnv[s->name] = "Int";
                else {
                    std::string collection = surfaceTypeIn(*s->expr2, env);
                    if (collection.rfind("Array<", 0) == 0 && collection.back() == '>')
                        bodyEnv[s->name] = collection.substr(6, collection.size() - 7);
                }
            }
            scanCallsStmtsIn(s->body, bodyEnv, functionNames, visit);
        }
        if (!s->elseBody.empty()) scanCallsStmtsIn(s->elseBody, env, functionNames, visit);
    }
}

// ---------- driver ----------
void TypeChecker::check() {
    // Resolve omitted parameter types from statically recognizable call-site
    // values (literals, arrays, struct literals, and simple expressions).
    std::map<std::string, std::vector<std::vector<std::string>>> callTypes;
    std::map<std::string, std::map<size_t, std::string>> inferredFunctionParams;
    std::set<std::string> functionNames;
    for (const auto& fn : prog_.funcs) functionNames.insert(fn.name);
    for (const auto& owner : prog_.funcs) {
        std::map<std::string, std::string> env;
        for (const auto& param : owner.params)
            if (!param.typeAnn.empty()) env[param.name] = param.typeAnn;
        scanCallsStmtsIn(owner.body, env, functionNames, [&](const Expr& call, const std::map<std::string, std::string>& callEnv) {
            const FuncDef* target = findFunc(call.name);
            std::string targetName = call.name;
            if (!target) {
                auto alias = callEnv.find(call.name);
                if (alias != callEnv.end() && alias->second.rfind("@fn:", 0) == 0) {
                    targetName = alias->second.substr(4);
                    target = findFunc(targetName);
                }
            }
            if (!target || target->params.size() != call.args.size()) return;
            auto& types = callTypes[targetName];
            std::vector<std::string> args;
            for (const auto& arg : call.args) args.push_back(surfaceCallType(*arg, callEnv, functionNames));
            types.push_back(std::move(args));
        });
    }
    for (auto& fn : prog_.funcs) {
        auto uses = callTypes.find(fn.name);
        for (size_t i = 0; i < fn.params.size(); ++i) {
            if (!fn.params[i].typeAnn.empty() || inferredFunctionParams[fn.name].count(i)) continue;
            std::string inferred;
            if (uses != callTypes.end()) {
                for (const auto& call : uses->second) {
                    if (i >= call.size() || call[i].empty()) continue;
                    const std::string& candidate = call[i];
                    if (inferred.empty()) inferred = candidate;
                    else if (inferred != candidate &&
                             (inferred == "Int" || inferred == "Float") &&
                             (candidate == "Int" || candidate == "Float")) inferred = "Float";
                    else if (inferred != candidate)
                        throw CompileError("cannot infer one type for parameter '" + fn.params[i].name +
                                           "' in function '" + fn.name + "' (call sites disagree)", fn.params[i].pos);
                }
            }
            if (inferred.rfind("@fn:", 0) == 0)
                inferredFunctionParams[fn.name][i] = inferred.substr(4);
            else if (!inferred.empty())
                fn.params[i].typeAnn = inferred;
        }
    }

    // A small fixed-point pass propagates argument types through higher-order
    // calls such as apply(plus_one, 41), where apply invokes its function param.
    for (const auto& owner : prog_.funcs) {
        std::map<std::string, std::string> env;
        for (size_t i = 0; i < owner.params.size(); ++i) {
            const auto& p = owner.params[i];
            if (!p.typeAnn.empty()) env[p.name] = p.typeAnn;
            else if (inferredFunctionParams[owner.name].count(i))
                env[p.name] = "@fn:" + inferredFunctionParams[owner.name][i];
        }
        scanCallsStmtsIn(owner.body, env, functionNames, [&](const Expr& call, const std::map<std::string, std::string>& callEnv) {
            const FuncDef* target = findFunc(call.name);
            std::string targetName = call.name;
            if (!target) {
                auto alias = callEnv.find(call.name);
                if (alias != callEnv.end() && alias->second.rfind("@fn:", 0) == 0) {
                    targetName = alias->second.substr(4);
                    target = findFunc(targetName);
                }
            }
            if (!target || target->params.size() != call.args.size()) return;
            auto& types = callTypes[targetName];
            std::vector<std::string> args;
            for (const auto& arg : call.args) args.push_back(surfaceCallType(*arg, callEnv, functionNames));
            types.push_back(std::move(args));
        });
    }
    for (auto& fn : prog_.funcs) {
        auto uses = callTypes.find(fn.name);
        for (size_t i = 0; i < fn.params.size(); ++i) {
            if (!fn.params[i].typeAnn.empty() || inferredFunctionParams[fn.name].count(i)) continue;
            std::string inferred;
            if (uses != callTypes.end()) {
                for (const auto& call : uses->second) {
                    if (i >= call.size() || call[i].empty()) continue;
                    const std::string& candidate = call[i];
                    if (inferred.empty()) inferred = candidate;
                    else if (inferred != candidate && (inferred == "Int" || inferred == "Float") &&
                             (candidate == "Int" || candidate == "Float")) inferred = "Float";
                    else if (inferred != candidate)
                        throw CompileError("cannot infer one type for parameter '" + fn.params[i].name +
                                           "' in function '" + fn.name + "' (call sites disagree)", fn.params[i].pos);
                }
            }
            if (inferred.rfind("@fn:", 0) == 0) inferredFunctionParams[fn.name][i] = inferred.substr(4);
            else if (!inferred.empty()) fn.params[i].typeAnn = inferred;
        }
    }

    // struct definitions
    for (const auto& sd : prog_.structs) {
        std::vector<std::string> seen;
        for (const auto& f : sd.fields) {
            if (f.typeAnn.empty())
                throw CompileError("struct field '" + f.name + "' needs a type annotation", f.pos);
            Type ann = resolveTypeAnn(f.typeAnn, f.pos);
            if (f.name == sd.name)
                throw CompileError("struct name cannot be reused as field name in " + sd.name, f.pos);
            (void)ann;
            for (const auto& seenF : seen)
                if (seenF == f.name) throw CompileError("duplicate field '" + f.name + "' in struct " + sd.name, f.pos);
            seen.push_back(f.name);
        }
    }
    // no struct named like builtin types
    for (const auto& sd : prog_.structs) {
        if (sd.name == "Int" || sd.name == "Float" || sd.name == "Bool" || sd.name == "String" || sd.name == "Array")
            throw CompileError("cannot use builtin type name '" + sd.name + "' as struct name", sd.pos);
    }
    // duplicate struct definitions
    for (size_t i = 0; i < prog_.structs.size(); i++)
        for (size_t j = i + 1; j < prog_.structs.size(); j++)
            if (prog_.structs[i].name == prog_.structs[j].name)
                throw CompileError("duplicate struct '" + prog_.structs[i].name + "'", prog_.structs[j].pos);

    // functions
    for (auto& fn : prog_.funcs) {
        if (isBuiltinName(fn.name))
            throw CompileError("cannot redefine builtin '" + fn.name + "'", fn.pos);
        // Parameter types are inferred from call sites when possible. A passed
        // function carries its concrete native signature through this map.
        std::vector<std::string> seenParams;
        auto& signatureParams = resolvedParamTypes[fn.name];
        signatureParams.clear();
        for (size_t i = 0; i < fn.params.size(); ++i) {
            const auto& p = fn.params[i];
            auto fnParam = inferredFunctionParams[fn.name].find(i);
            if (p.typeAnn.empty() && fnParam == inferredFunctionParams[fn.name].end())
                throw CompileError("cannot infer type of parameter '" + p.name + "' in function '" + fn.name +
                                   "'; add an annotation or call it with a value of known type", p.pos);
            if (!p.typeAnn.empty()) {
                signatureParams.push_back(resolveTypeAnn(p.typeAnn, p.pos));
            } else {
                auto passedParams = resolvedParamTypes.find(fnParam->second);
                auto passedReturn = resolvedReturnTypes.find(fnParam->second);
                if (findFunc(fnParam->second) == nullptr || passedParams == resolvedParamTypes.end() || passedReturn == resolvedReturnTypes.end())
                    throw CompileError("function '" + fnParam->second + "' must be defined before it is passed to '" + fn.name + "'", p.pos);
                Type functionType; functionType.cls = TC::Function;
                functionType.signature = std::make_shared<FunctionSig>();
                functionType.signature->params = passedParams->second;
                functionType.signature->result = passedReturn->second;
                signatureParams.push_back(functionType);
            }
            for (const auto& sp : seenParams)
                if (sp == p.name) throw CompileError("duplicate parameter '" + p.name + "'", p.pos);
            seenParams.push_back(p.name);
        }
        // duplicate function definitions
        for (const auto& other : prog_.funcs) {
            if (&other != &fn && other.name == fn.name)
                throw CompileError("duplicate function '" + fn.name + "'", fn.pos);
        }
        // main checks
        if (fn.name == "main") {
            if (!fn.params.empty()) throw CompileError("main() cannot take parameters", fn.pos);
            Type rt;
            if (!fn.returnTypeAnn.empty()) rt = resolveTypeAnn(fn.returnTypeAnn, fn.pos);
            else {
                // infer
                rt = mkVoid();
            }
            if (!rt.isVoid() && rt.cls != TC::Int)
                throw CompileError("main() must return void or Int (got " + rt.name() + ")", fn.pos);
        }

        // check the body
        curFunc_ = &fn;
        scopes_.clear();
        scopes_.push_back(Scope{});
        for (size_t i = 0; i < fn.params.size(); ++i)
            scopes_.back().symbols.push_back({fn.params[i].name, resolvedParamTypes[fn.name][i], false, fn.params[i].pos});
        checkStmts(&fn, fn.body);
        scopes_.clear();
        curFunc_ = nullptr;
        // store resolved return type
        if (!fn.returnTypeAnn.empty())
            resolvedReturnTypes[fn.name] = resolveTypeAnn(fn.returnTypeAnn, fn.pos);
    }

    // validate that every function used has a definition (skip — call site handles)
    // fill resolvedReturnTypes for unannotated functions
    for (auto& fn : prog_.funcs) {
        if (!resolvedReturnTypes.count(fn.name)) resolvedReturnTypes[fn.name] = mkVoid();
    }
}

} // namespace piskra
