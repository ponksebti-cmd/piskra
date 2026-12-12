#include "typecheck.h"
#include "util.h"
#include <algorithm>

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
    }
    return "?";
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
            auto* sym = lookupGuard(e.name, e.pos);
            e.type = sym->type;
            return e.type;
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
            // user-defined function
            const FuncDef* fn = findFunc(e.name);
            if (!fn) throw CompileError("unknown function '" + e.name + "'", e.pos);
            if (fn->params.size() != e.args.size())
                throw CompileError(
                    "function '" + e.name + "' expects " + std::to_string(fn->params.size()) +
                    " argument(s), got " + std::to_string(e.args.size()), e.pos);
            for (size_t i = 0; i < fn->params.size(); i++) {
                Type argTy = infer(*e.args[i]);
                Type paramTy = resolveTypeAnn(fn->params[i].typeAnn, fn->params[i].pos);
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
    // unannotated: infer from return statements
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
                Type want = inferTarget(*s->target);
                Type vt = infer(*s->expr);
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
                Type itTy = infer(*s->expr2);
                if (itTy.cls != TC::Array)
                    throw CompileError("for-in requires an Array (got " + itTy.name() + ")", s->pos);
                scopes_.push_back(Scope{});
                Type elemTy = *itTy.elem;
                scopes_.back().symbols.push_back({s->name, elemTy, false, s->pos});
                checkStmts(fn, s->body);
                scopes_.pop_back();
                break;
            }
            case StmtKind::Return: {
                Type rt = annotatedReturnType(*fn);
                if (!s->expr) {
                    if (!rt.isVoid())
                        throw CompileError("function '" + fn->name + "' is expected to return " + rt.name() + " — missing a return value", s->pos);
                    break;
                }
                Type t = infer(*s->expr);
                if (rt.isVoid())
                    throw CompileError("void function '" + fn->name + "' cannot return a value", s->pos);
                if (rt != t) {
                    if (!(rt.cls == TC::Float && t.cls == TC::Int))
                        throw CompileError("return type mismatch: function '" + fn->name + "' should return " + rt.name() + " but returns " + t.name(), s->pos);
                }
                // record resolved return type (unannotated case)
                if (fn->returnTypeAnn.empty()) {
                    auto it = resolvedReturnTypes.find(fn->name);
                    if (it == resolvedReturnTypes.end()) resolvedReturnTypes[fn->name] = t;
                    else if (it->second != t) throw CompileError("inconsistent return types in function '" + fn->name + "'", s->pos);
                }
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

// ---------- driver ----------
void TypeChecker::check() {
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
        // param name uniqueness + required annotations
        std::vector<std::string> seenParams;
        for (const auto& p : fn.params) {
            if (p.typeAnn.empty())
                throw CompileError("parameter '" + p.name + "' in function '" + fn.name + "' needs a type annotation (e.g. '" + p.name + ": Int')", p.pos);
            resolveTypeAnn(p.typeAnn, p.pos);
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
        for (const auto& p : fn.params)
            scopes_.back().symbols.push_back({p.name, resolveTypeAnn(p.typeAnn, p.pos), false, p.pos});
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
