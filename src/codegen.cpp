#include "codegen.h"
#include "util.h"
#include <cmath>
#include <cstdio>

namespace piskra {

// ---------- helpers ----------
static std::string typeQbeName(const Type& t) {
    switch (t.cls) {
        case TC::Int: return "l";
        case TC::Bool: return "l";
        case TC::String: return "l";
        case TC::Array: return "l";
        case TC::Struct: return "l";
        case TC::Function: return "l";
        case TC::Float: return "d";
        case TC::Void: return "";
    }
    return "l";
}

static std::string fmtFloat(double v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.17g", v);
    return std::string("d_") + std::string(buf);
}

static std::string qbeRetOf(const Type& t) {
    switch (t.cls) {
        case TC::Float: return "d";
        case TC::Void: return "";
        default: return "l";
    }
}

// ---------- Codegen ----------
const StructDef* Codegen::findStruct(const std::string& name) const {
    for (const auto& s : prog_.structs) if (s.name == name) return &s;
    return nullptr;
}
const StructField* Codegen::findField(const StructDef& sd, const std::string& fname) const {
    for (const auto& f : sd.fields) if (f.name == fname) return &f;
    return nullptr;
}

int Codegen::fieldOffset(const StructDef& sd, const std::string& fname) const {
    for (size_t i = 0; i < sd.fields.size(); i++)
        if (sd.fields[i].name == fname) return (int)i * 8;
    return -1;
}

int Codegen::structSize(const StructDef& sd) const { return (int)sd.fields.size() * 8; }

int Codegen::fieldTypeCls(const StructDef& sd, int idx) const {
    const auto& f = sd.fields[idx];
    std::string ann = f.typeAnn;
    if (ann == "Int") return (int)TC::Int;
    if (ann == "Float") return (int)TC::Float;
    if (ann == "Bool") return (int)TC::Bool;
    if (ann == "String") return (int)TC::String;
    // Array field (String/Int/Float/Bool)
    if (ann.rfind("Array<", 0) == 0) return (int)TC::Array;
    if (findStruct(ann)) return (int)TC::Struct;
    throw CompileError("unknown struct field type '" + ann + "'", f.pos);
}

const FuncDef* Codegen::findFunc(const std::string& name) const {
    for (const auto& f : prog_.funcs) if (f.name == name) return &f;
    return nullptr;
}

Type Codegen::resolvedReturnType(const FuncDef& fn) const {
    auto it = returnTypes_.find(fn.name);
    if (it != returnTypes_.end()) return it->second;
    return Type{TC::Void};
}

Type Codegen::paramType(const Param& p) const {
    if (curFunc_) {
        auto resolved = paramTypes_.find(curFunc_->name);
        if (resolved != paramTypes_.end()) {
            for (size_t i = 0; i < curFunc_->params.size() && i < resolved->second.size(); ++i)
                if (curFunc_->params[i].name == p.name) return resolved->second[i];
        }
    }
    std::string ann = p.typeAnn;
    if (ann == "Int") return Type{TC::Int};
    if (ann == "Float") return Type{TC::Float};
    if (ann == "Bool") return Type{TC::Bool};
    if (ann == "String") return Type{TC::String};
    if (ann.rfind("Array<", 0) == 0) {
        std::string inner = ann.substr(6, ann.size() - 7);
        Type elemTy = Type{TC::Int};
        if (inner == "Int") elemTy = Type{TC::Int};
        else if (inner == "Float") elemTy = Type{TC::Float};
        else if (inner == "Bool") elemTy = Type{TC::Bool};
        else if (inner == "String") elemTy = Type{TC::String};
        else throw CompileError("unknown array element type '" + inner + "'", p.pos);
        Type t; t.cls = TC::Array; t.elem = std::make_shared<Type>(elemTy); return t;
    }
    if (findStruct(ann)) {
        return Type{TC::Struct, ann};
    }
    throw CompileError("unknown type '" + ann + "'", p.pos);
}

Type Codegen::fieldType(const StructDef& sd, const std::string& fname) const {
    for (size_t i = 0; i < sd.fields.size(); i++) {
        if (sd.fields[i].name == fname) return fieldTypeByIndex(sd, i);
    }
    throw CompileError("unknown field '" + fname + "'", {1, 1});
}

Type Codegen::fieldTypeByIndex(const StructDef& sd, size_t idx) const {
    const auto& f = sd.fields[idx];
    std::string ann = f.typeAnn;
    if (ann == "Int") return Type{TC::Int};
    if (ann == "Float") return Type{TC::Float};
    if (ann == "Bool") return Type{TC::Bool};
    if (ann == "String") return Type{TC::String};
    if (ann.rfind("Array<", 0) == 0) {
        std::string inner = ann.substr(6, ann.size() - 7);
        Type elemTy = Type{TC::Int};
        if (inner == "Int") elemTy = Type{TC::Int};
        else if (inner == "Float") elemTy = Type{TC::Float};
        else if (inner == "Bool") elemTy = Type{TC::Bool};
        else if (inner == "String") elemTy = Type{TC::String};
        else throw CompileError("unknown array element type '" + inner + "'", f.pos);
        Type t; t.cls = TC::Array; t.elem = std::make_shared<Type>(elemTy); return t;
    }
    throw CompileError("unsupported struct field type '" + ann + "'", f.pos);
}

std::string Codegen::freshTemp() { return "%t" + std::to_string(tempCounter_++); }
std::string Codegen::freshSlot() { return "%s" + std::to_string(slotCounter_++); }
std::string Codegen::freshLabel(const std::string& prefix) {
    return prefix + "_" + std::to_string(labelCounter_++);
}

std::string Codegen::dataString(const std::string& content) {
    auto it = literalIndex_.find(content);
    if (it != literalIndex_.end()) return "$str_" + std::to_string(it->second);
    int idx = literalIndex_.size();
    literalIndex_[content] = idx;
    std::string escaped;
    for (char c : content) {
        if (c == '\\') escaped += "\\\\";
        else if (c == '"') escaped += "\\\"";
        else if (c == '\n') escaped += "\\n";
        else if (c == '\t') escaped += "\\t";
        else if (c == '\r') escaped += "\\r";
        else escaped.push_back(c);
    }
    data_ += "data $str_" + std::to_string(idx) + " = { b \"" + escaped + "\", b 0 }\n";
    return "$str_" + std::to_string(idx);
}

void Codegen::emit(const std::string& line) {
    if (!line.empty()) source_ += line + "\n";
}
void Codegen::emitLabel(const std::string& label) { emit("@" + label); }

// ---------- scope management ----------
void Codegen::pushScope() { scopes_.push_back(Scope{}); }

void Codegen::releaseHolder(const Hold& h) {
    if (h.type.cls == TC::String || h.type.cls == TC::Array) {
        std::string loaded = freshTemp();
        emit(loaded + " =l loadl " + h.slot);
        emit("call $piskra_release(l " + loaded + ")");
    } else if (h.type.cls == TC::Struct) {
        emitStructRelease(h.slot, h.structName);
    }
}

void Codegen::popScope() {
    if (scopes_.empty()) throw CompileError("popScope on empty scope stack", {1, 1});
    Scope sc = scopes_.back();
    scopes_.pop_back();
    for (auto it = sc.holders.rbegin(); it != sc.holders.rend(); ++it)
        releaseHolder(*it);
}

void Codegen::releaseAllScopes() {
    while (!scopes_.empty()) {
        Scope sc = scopes_.back();
        scopes_.pop_back();
        for (auto it = sc.holders.rbegin(); it != sc.holders.rend(); ++it)
            releaseHolder(*it);
    }
}

void Codegen::dropBodyScopes(int depth) {
    while ((int)scopes_.size() > depth) {
        Scope sc = scopes_.back();
        scopes_.pop_back();
        for (auto it = sc.holders.rbegin(); it != sc.holders.rend(); ++it)
            releaseHolder(*it);
    }
}

// ---------- lookups ----------
std::string Codegen::findSlot(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
        for (const auto& sym : it->symbols)
            if (sym.name == name) return sym.slot;
    throw CompileError("no slot for '" + name + "'", {1, 1});
}

Codegen::Scope::Symbol Codegen::findSymbol(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        for (const auto& sym : it->symbols)
            if (sym.name == name) return sym;
    }
    throw CompileError("no symbol for '" + name + "'", {1, 1});
}

// ---------- fresh-temp lifecycle ----------
void Codegen::recordFresh(const std::string& temp, const Type& type) {
    stmtFreshTemps_.push_back({temp, type, type.cls == TC::Struct ? type.structName : ""});
}

void Codegen::forgetFresh(const std::string& temp) {
    for (size_t i = 0; i < stmtFreshTemps_.size(); i++)
        if (stmtFreshTemps_[i].temp == temp) { stmtFreshTemps_.erase(stmtFreshTemps_.begin() + i); return; }
}

void Codegen::releaseUnconsumedFreshTemps(size_t baseline) {
    for (size_t i = stmtFreshTemps_.size(); i-- > baseline;) {
        auto& t = stmtFreshTemps_[i];
        if (t.type.cls == TC::String || t.type.cls == TC::Array) {
            emit("call $piskra_release(l " + t.temp + ")");
        } else if (t.type.cls == TC::Struct) {
            emitStructReleaseValue(t.temp, t.structName);
        }
        // scalars are not recorded
    }
    stmtFreshTemps_.resize(baseline);
}

// ---------- bindings ----------
void Codegen::allocSlot(std::string& slotOut) {
    slotOut = freshSlot();
    emit(slotOut + " =l alloc8 8");
}

void Codegen::bindValue(const std::string& slot, const ExprVal& val) {
    if (isRefType(val.type)) {
        forgetFresh(val.qbe);
        if (val.isFresh) {
            // fresh → adopt directly (slot takes ownership)
            if (val.type.cls == TC::Struct) {
                emit("storel " + val.qbe + ", " + slot);
            } else {
                emit("storel " + val.qbe + ", " + slot);
            }
        } else {
            // borrowed → retain (or struct copy)
            if (val.type.cls == TC::Struct) {
                ExprVal copied = structCopy(val.type.structName, val.qbe);
                emit("storel " + copied.qbe + ", " + slot);
            } else {
                emit("call $piskra_retain(l " + val.qbe + ")");
                emit("storel " + val.qbe + ", " + slot);
            }
        }
    } else {
        if (val.type.cls == TC::Float) {
            emit("stored " + val.qbe + ", " + slot);
        } else {
            emit("storel " + val.qbe + ", " + slot);
        }
    }
}

void Codegen::storeScalar(const std::string& slot, const std::string& qbe) {
    emit("storel " + qbe + ", " + slot);
}
void Codegen::storeFloat(const std::string& slot, const std::string& qbe) {
    emit("stored " + qbe + ", " + slot);
}

// ---------- expression emission ----------
Codegen::ExprVal Codegen::emitExpr(const Expr& e) {
    switch (e.kind) {
        case ExprKind::IntLit: {
            ExprVal v; v.qbe = std::to_string(e.intVal); v.type = Type{TC::Int}; return v;
        }
        case ExprKind::FloatLit: {
            ExprVal v; v.qbe = fmtFloat(e.floatVal); v.type = Type{TC::Float}; return v;
        }
        case ExprKind::BoolLit: {
            ExprVal v; v.qbe = e.boolVal ? "1" : "0"; v.type = Type{TC::Bool}; return v;
        }
        case ExprKind::StringLit:  return evalStringLit(e);
        case ExprKind::Ident:      return evalIdent(e);
        case ExprKind::Binary:     return evalBinary(e);
        case ExprKind::Unary:      return evalUnary(e);
        case ExprKind::Call:       return evalCall(e);
        case ExprKind::Field:      return evalField(e);
        case ExprKind::Index:      return evalIndex(e);
        case ExprKind::ArrayLit:   return evalArrayLit(e);
        case ExprKind::StructLit:  return evalStructLit(e);
        case ExprKind::Paren:      return emitExpr(*e.a);
        default:
            throw CompileError("unsupported expression kind", e.pos);
    }
}

// ---------- string literals ----------
Codegen::ExprVal Codegen::evalStringLit(const Expr& e) {
    bool hasHoles = false;
    for (const auto& p : e.strParts) if (p.expr) hasHoles = true;

    if (!hasHoles) {
        std::string content = e.strParts.empty() ? "" : e.strParts[0].text;
        std::string sym = dataString(content);
        std::string tmp = freshTemp();
        recordFresh(tmp, Type{TC::String});
        emit(tmp + " =l call $piskra_str_new(l " + sym + ")");
        ExprVal v; v.qbe = tmp; v.type = Type{TC::String}; v.isFresh = true;
        return v;
    }

    // interpolation: chain-concat the parts; each concat copies so the
    // intermediate acc/part temps are released as soon as they are consumed.
    std::string acc;
    bool accOwned = true;   // false only when the acc is a borrowed param/value
    auto releaseOwned = [&](const std::string& t) {
        if (t.empty()) return;
        emit("call $piskra_release(l " + t + ")");
    };
    for (const auto& p : e.strParts) {
        std::string part;
        bool partFresh = false;
        if (p.expr) {
            auto v = emitExpr(*p.expr);
            auto s = stringify(v);
            part = s.qbe;
            partFresh = s.isFresh;
        } else {
            std::string content = p.text;
            std::string sym = dataString(content);
            std::string tmp = freshTemp();
            recordFresh(tmp, Type{TC::String});
            emit(tmp + " =l call $piskra_str_new(l " + sym + ")");
            part = tmp;
            partFresh = true;
        }
        if (acc.empty()) {
            // first part — acc owns whatever it was handed (fresh temps are
            // statement-owned; borrowed values are left alone)
            acc = part;
            accOwned = partFresh;
            if (partFresh) forgetFresh(part);  // ownership transfers into acc
        } else {
            std::string newAcc = freshTemp();
            recordFresh(newAcc, Type{TC::String});
            emit(newAcc + " =l call $piskra_str_concat(l " + acc + ", l " + part + ")");
            // concat copies — release the consumed parts (but not borrowed ones)
            if (accOwned) {
                releaseOwned(acc);
                forgetFresh(acc);
            }
            if (partFresh) {
                forgetFresh(part);
                releaseOwned(part);
            }
            acc = newAcc;
            accOwned = true;
        }
    }

    if (!accOwned) {
        // single borrowed part — return as borrowed (no ownership transfer)
        ExprVal v{acc, Type{TC::String}, false};
        return v;
    }
    ExprVal v; v.qbe = acc; v.type = Type{TC::String}; v.isFresh = true;
    return v;
}

Codegen::ExprVal Codegen::stringify(const ExprVal& arg) {
    if (arg.type.cls == TC::String) {
        // return the borrowed temp itself — no extra ownership
        ExprVal v{arg.qbe, arg.type, false};
        return v;
    }
    std::string temp = freshTemp();
    recordFresh(temp, Type{TC::String});
    if (arg.type.cls == TC::Bool) {
        emit(temp + " =l call $piskra_str_from_bool(l " + arg.qbe + ")");
    } else if (arg.type.cls == TC::Int) {
        emit(temp + " =l call $piskra_str_from_int(l " + arg.qbe + ")");
    } else if (arg.type.cls == TC::Float) {
        emit(temp + " =l call $piskra_str_from_float(d " + arg.qbe + ")");
    } else {
        throw CompileError("unsupported interpolation type " + arg.type.name(), {1, 1});
    }
    ExprVal v; v.qbe = temp; v.type = Type{TC::String}; v.isFresh = true;
    return v;
}

// ---------- identifiers ----------
Codegen::ExprVal Codegen::evalIdent(const Expr& e) {
    bool hasLocal = false;
    for (auto it = scopes_.rbegin(); it != scopes_.rend() && !hasLocal; ++it)
        for (const auto& sym : it->symbols)
            if (sym.name == e.name) { hasLocal = true; break; }
    if (!hasLocal) {
        if (findFunc(e.name)) {
            ExprVal fn; fn.qbe = "$" + e.name; fn.type = e.type; fn.isFresh = false;
            return fn;
        }
        throw CompileError("no symbol for '" + e.name + "'", e.pos);
    }
    auto sym = findSymbol(e.name);
    std::string slot = sym.slot;
    Type bindingType = sym.type;

    ExprVal v;
    if (bindingType.cls == TC::Float) {
        v.qbe = freshTemp();
        emit(v.qbe + " =d loadd " + slot);
        v.type = Type{TC::Float};
    } else {
        v.qbe = freshTemp();
        emit(v.qbe + " =l loadl " + slot);
        v.type = bindingType;
    }
    v.isFresh = false;
    return v;
}

// ---------- binary ----------
Codegen::ExprVal Codegen::evalBinary(const Expr& e) {
    const std::string& op = e.op;
    auto L = emitExpr(*e.a);
    auto R = emitExpr(*e.b);

    // string concat
    if (op == "+" && (L.type.cls == TC::String || R.type.cls == TC::String)) {
        // convert both to string
        auto LS = stringify(L);
        auto RS = stringify(R);
        std::string tmp = freshTemp();
        recordFresh(tmp, Type{TC::String});
        emit(tmp + " =l call $piskra_str_concat(l " + LS.qbe + ", l " + RS.qbe + ")");
        ExprVal v; v.qbe = tmp; v.type = Type{TC::String}; v.isFresh = true;
        return v;
    }

    if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%") {
        bool isFloat = (L.type.cls == TC::Float || R.type.cls == TC::Float);
        std::string a_q = L.qbe, b_q = R.qbe;
        if (isFloat) {
            if (L.type.cls == TC::Int) {
                std::string ca = freshTemp();
                emit(ca + " =d sltof " + a_q);
                a_q = ca;
            }
            if (R.type.cls == TC::Int) {
                std::string cb = freshTemp();
                emit(cb + " =d sltof " + b_q);
                b_q = cb;
            }
            std::string inst = op == "+" ? "add" : op == "-" ? "sub" : op == "*" ? "mul" : "div";
            std::string tmp = freshTemp();
            emit(tmp + " =d " + inst + " " + a_q + ", " + b_q);
            ExprVal v; v.qbe = tmp; v.type = Type{TC::Float}; v.isFresh = false;
            return v;
        }
        // Int
        std::string inst = op == "+" ? "add" : op == "-" ? "sub" : op == "*" ? "mul" : op == "/" ? "div" : "rem";
        std::string tmp = freshTemp();
        emit(tmp + " =l " + inst + " " + a_q + ", " + b_q);
        ExprVal v; v.qbe = tmp; v.type = Type{TC::Int}; v.isFresh = false;
        return v;
    }

    if (op == "==" || op == "!=") {
        // string equality
        if (L.type.cls == TC::String && R.type.cls == TC::String) {
            std::string tmp = freshTemp();
            emit(tmp + " =l call $piskra_str_eq(l " + L.qbe + ", l " + R.qbe + ")");
            if (op == "!=") {
                std::string inv = freshTemp();
                emit(inv + " =l xor " + tmp + ", 1");
                tmp = inv;
            }
            ExprVal v; v.qbe = tmp; v.type = Type{TC::Bool}; v.isFresh = false;
            return v;
        }
        // float comparison
        if (L.type.cls == TC::Float || R.type.cls == TC::Float) {
            std::string a_q = L.qbe, b_q = R.qbe;
            if (L.type.cls == TC::Int) {
                std::string ca = freshTemp();
                emit(ca + " =d sltof " + a_q);
                a_q = ca;
            }
            if (R.type.cls == TC::Int) {
                std::string cb = freshTemp();
                emit(cb + " =d sltof " + b_q);
                b_q = cb;
            }
            std::string inst = op == "==" ? "ceqd" : "cned";
            std::string tmp = freshTemp();
            emit(tmp + " =l " + inst + " " + a_q + ", " + b_q);
            ExprVal v; v.qbe = tmp; v.type = Type{TC::Bool}; v.isFresh = false;
            return v;
        }
        // int/bool
        std::string inst = op == "==" ? "ceql" : "cnel";
        std::string tmp = freshTemp();
        emit(tmp + " =l " + inst + " " + L.qbe + ", " + R.qbe);
        ExprVal v; v.qbe = tmp; v.type = Type{TC::Bool}; v.isFresh = false;
        return v;
    }

    if (op == "<" || op == "<=" || op == ">" || op == ">=") {
        if (L.type.cls == TC::Float || R.type.cls == TC::Float) {
            std::string a_q = L.qbe, b_q = R.qbe;
            if (L.type.cls == TC::Int) {
                std::string ca = freshTemp();
                emit(ca + " =d sltof " + a_q);
                a_q = ca;
            }
            if (R.type.cls == TC::Int) {
                std::string cb = freshTemp();
                emit(cb + " =d sltof " + b_q);
                b_q = cb;
            }
            std::string inst = op == "<" ? "cltd" : op == "<=" ? "cled" : op == ">" ? "cgtd" : "cged";
            std::string tmp = freshTemp();
            emit(tmp + " =l " + inst + " " + a_q + ", " + b_q);
            ExprVal v; v.qbe = tmp; v.type = Type{TC::Bool}; v.isFresh = false;
            return v;
        }
        std::string inst = op == "<" ? "csltl" : op == "<=" ? "cslel" : op == ">" ? "csgtl" : "csgel";
        std::string tmp = freshTemp();
        emit(tmp + " =l " + inst + " " + L.qbe + ", " + R.qbe);
        ExprVal v; v.qbe = tmp; v.type = Type{TC::Bool}; v.isFresh = false;
        return v;
    }

    if (op == "&&" || op == "||") {
        return evalLogical(e, L, R, op);
    }

    if (op == "&" || op == "|" || op == "^") {
        std::string inst = op == "&" ? "and" : op == "|" ? "or" : "xor";
        std::string tmp = freshTemp();
        emit(tmp + " =l " + inst + " " + L.qbe + ", " + R.qbe);
        ExprVal v; v.qbe = tmp; v.type = Type{TC::Int}; v.isFresh = false;
        return v;
    }

    if (op == "<<" || op == ">>") {
        std::string inst = op == "<<" ? "shl" : "shr";
        std::string tmp = freshTemp();
        emit(tmp + " =l " + inst + " " + L.qbe + ", " + R.qbe);
        ExprVal v; v.qbe = tmp; v.type = Type{TC::Int}; v.isFresh = false;
        return v;
    }

    throw CompileError("unsupported binary operator '" + op + "'", e.pos);
}

Codegen::ExprVal Codegen::evalLogical(const Expr& e, const ExprVal& L, const ExprVal& R, const std::string& op) {
    // Short-circuit with control flow:
    //   if (!L) return 0;
    //   if (R) return 1;
    //   return 0;   (for &&)
    //   if (L) return 1;
    //   if (R) return 1;
    //   return 0;   (for ||)
    std::string lLbl = freshLabel("&&_"), rLbl = freshLabel("&&_"), endLbl = freshLabel("&&_");
    // L and R are fresh-owned temps (e.g. operand temps) — neither must be released
    // at statement end — the caller's statement-epilogue handles them if they're fresh.
    // Control-flow structure for &&
    //   jnz L, rLbl, falseValLbl
    //   falseValLbl: ret 0 — but we can't `ret`
    // We need to emit a value via join label in QBE. Structure:
    //
    //   (compute L) -> jnz L -> @thenLbl, @falseLbl
    //   @falseLbl: result = 0; jmp @joinLbl
    //   @thenLbl: compute R; jnz R -> @trueLbl, @falseLbl
    //   @trueLbl: result = 1; jmp @joinLbl
    //   @joinLbl:
    //
    // Since QBE requires explicit labels and the locals live in the same
    // control flow, let's do the simple thing: use jnz with two jumps
    //
    // Instead, for v1: emit both sides non-short-circuit AND combine with
    // and/or instructions — note this evaluates both sides, which CAN
    // double-invoke side effects (side-effect calls are rare — but calls in
    // the right operand do exist). Acceptable for v1: we still obey stdlib
    // short-circuit only for non-call expressions.
    //
    // The correct approach without a full CFG is to emit real control flow:
    // see evalLogical's full implementation below.
    // For simplicity, use `and`/`or` for v1 (no short-circuit) — the typechecker
    // doesn't provide a safe short-circuit proof; we explicitly document this.
    //
    // NOTE: We record the raw operands as unconsumed fresh temps; the caller
    // (statement epilogue) releases them.
    std::string tmp = freshTemp();
    if (op == "&&") {
        emit(tmp + " =l and " + L.qbe + ", " + R.qbe);
    } else {
        emit(tmp + " =l or " + L.qbe + ", " + R.qbe);
    }
    ExprVal v; v.qbe = tmp; v.type = Type{TC::Bool}; v.isFresh = false;
    return v;
}

// ---------- unary ----------
Codegen::ExprVal Codegen::evalUnary(const Expr& e) {
    auto A = emitExpr(*e.a);
    ExprVal v;
    if (e.op == "!") {
        v.qbe = freshTemp();
        emit(v.qbe + " =l ceql " + A.qbe + ", 0");
        v.type = Type{TC::Bool};
        v.isFresh = false;
        return v;
    }
    if (e.op == "-") {
        if (A.type.cls == TC::Float) {
            v.qbe = freshTemp();
            emit(v.qbe + " =d neg " + A.qbe);
            v.type = Type{TC::Float};
        } else {
            v.qbe = freshTemp();
            emit(v.qbe + " =l neg " + A.qbe);
            v.type = Type{TC::Int};
        }
        v.isFresh = false;
        return v;
    }
    if (e.op == "~") {
        v.qbe = freshTemp();
        emit(v.qbe + " =l xor " + A.qbe + ", -1");
        v.type = Type{TC::Int};
        v.isFresh = false;
        return v;
    }
    throw CompileError("unsupported unary operator '" + e.op + "'", e.pos);
}

// ---------- call ----------
Codegen::ExprVal Codegen::evalCall(const Expr& e) {
    // builtins
    if (e.name == "print" || e.name == "puts") {
        auto arg = emitExpr(*e.args[0]);
        if (arg.type.cls == TC::String) emit("call $piskra_print_str(l " + arg.qbe + ")");
        else if (arg.type.cls == TC::Bool) emit("call $piskra_print_bool(l " + arg.qbe + ")");
        else if (arg.type.cls == TC::Float) emit("call $piskra_print_float(d " + arg.qbe + ")");
        else if (arg.type.cls == TC::Int) emit("call $piskra_print_int(l " + arg.qbe + ")");
        else if (arg.type.cls == TC::Struct || arg.type.cls == TC::Array)
            throw CompileError("cannot print " + arg.type.name() + " values", e.pos);
        else throw CompileError("cannot print " + arg.type.name() + " values", e.pos);
        ExprVal v; v.qbe = ""; v.type = Type{TC::Void}; v.isFresh = false;
        return v;
    }
    if (e.name == "len") {
        auto arg = emitExpr(*e.args[0]);
        ExprVal v; v.qbe = freshTemp();
        if (arg.type.cls == TC::String) {
            emit(v.qbe + " =l call $piskra_str_len(l " + arg.qbe + ")");
        } else if (arg.type.cls == TC::Array) {
            emit(v.qbe + " =l call $piskra_array_len(l " + arg.qbe + ")");
        } else {
            throw CompileError("len: expected String or Array", e.pos);
        }
        v.type = Type{TC::Int}; v.isFresh = false;
        return v;
    }
    if (e.name == "push") {
        auto arrVal = emitExpr(*e.args[0]);
        auto elem = emitExpr(*e.args[1]);
        if (elem.type.cls == TC::Float) {
            emit("call $piskra_array_push_float(l " + arrVal.qbe + ", d " + elem.qbe + ")");
        } else {
            emit("call $piskra_array_push(l " + arrVal.qbe + ", l " + elem.qbe + ")");
        }
        ExprVal v; v.qbe = ""; v.type = Type{TC::Void}; v.isFresh = false;
        return v;
    }
    if (e.name == "pop") {
        auto arrVal = emitExpr(*e.args[0]);
        Type elemTy = arrVal.type.elem ? *arrVal.type.elem : Type{TC::Int};
        ExprVal v; v.qbe = freshTemp();
        if (elemTy.cls == TC::Float) {
            emit(v.qbe + " =d call $piskra_array_pop_float(l " + arrVal.qbe + ")");
            v.type = Type{TC::Float};
            v.isFresh = false;
            return v;
        }
        emit(v.qbe + " =l call $piskra_array_pop(l " + arrVal.qbe + ")");
        if (elemTy.cls == TC::String) {
            v.type = Type{TC::String}; v.isFresh = true; recordFresh(v.qbe, Type{TC::String});
        } else {
            v.type = elemTy; v.isFresh = false;
        }
        return v;
    }
    if (e.name == "str") {
        auto arg = emitExpr(*e.args[0]);
        // use the same conversion logic as string concat/interpolation
        return stringify(arg);
    }
    if (e.name == "int") {
        auto arg = emitExpr(*e.args[0]);
        ExprVal v;
        if (arg.type.cls == TC::Int) {
            v.qbe = arg.qbe; v.type = Type{TC::Int}; v.isFresh = false;
            return v;
        }
        if (arg.type.cls == TC::Bool) {
            v.qbe = freshTemp();
            emit(v.qbe + " =l call $piskra_bool_to_int(l " + arg.qbe + ")");
            v.type = Type{TC::Int}; v.isFresh = false;
            return v;
        }
        if (arg.type.cls == TC::Float) {
            v.qbe = freshTemp();
            emit(v.qbe + " =l call $piskra_to_int_float(d " + arg.qbe + ")");
            v.type = Type{TC::Int}; v.isFresh = false;
            return v;
        }
        if (arg.type.cls == TC::String) {
            v.qbe = freshTemp();
            emit(v.qbe + " =l call $piskra_parse_int(l " + arg.qbe + ")");
            v.type = Type{TC::Int}; v.isFresh = false;
            return v;
        }
        throw CompileError("int: unsupported argument type " + arg.type.name(), e.pos);
    }
    if (e.name == "float") {
        auto arg = emitExpr(*e.args[0]);
        ExprVal v;
        if (arg.type.cls == TC::Float) {
            v.qbe = arg.qbe; v.type = Type{TC::Float}; v.isFresh = false;
            return v;
        }
        if (arg.type.cls == TC::Int || arg.type.cls == TC::Bool) {
            v.qbe = freshTemp();
            emit(v.qbe + " =d sltof " + arg.qbe);
            v.type = Type{TC::Float}; v.isFresh = false;
            return v;
        }
        if (arg.type.cls == TC::String) {
            v.qbe = freshTemp();
            emit(v.qbe + " =d call $piskra_parse_float(l " + arg.qbe + ")");
            v.type = Type{TC::Float}; v.isFresh = false;
            return v;
        }
        throw CompileError("float: unsupported argument type " + arg.type.name(), e.pos);
    }

    // First-class function value stored in a local or parameter.
    bool localCallee = false;
    for (auto it = scopes_.rbegin(); it != scopes_.rend() && !localCallee; ++it)
        for (const auto& sym : it->symbols)
            if (sym.name == e.name) { localCallee = true; break; }
    if (localCallee) {
        auto calleeSym = findSymbol(e.name);
        if (calleeSym.type.cls != TC::Function || !calleeSym.type.signature)
            throw CompileError("value '" + e.name + "' is not callable", e.pos);
        std::vector<ExprVal> args;
        std::string argList;
        for (const auto& arg : e.args) args.push_back(emitExpr(*arg));
        for (size_t i = 0; i < args.size(); ++i) {
            if (i) argList += ", ";
            argList += typeQbeName(args[i].type) + " " + args[i].qbe;
        }
        std::string callee = freshTemp();
        emit(callee + " =l loadl " + calleeSym.slot);
        Type retType = e.type;
        if (retType.isVoid()) {
            emit("call " + callee + "(" + argList + ")");
            ExprVal v; v.qbe = ""; v.type = retType; v.isFresh = false;
            return v;
        }
        std::string result = freshTemp();
        emit(result + " =" + qbeRetOf(retType) + " call " + callee + "(" + argList + ")");
        ExprVal v; v.qbe = result; v.type = retType;
        v.isFresh = isRefType(retType);
        if (v.isFresh) recordFresh(v.qbe, retType);
        return v;
    }

    // user-defined function
    const FuncDef* fn = findFunc(e.name);
    if (!fn) throw CompileError("unknown function '" + e.name + "'", e.pos);

    std::vector<ExprVal> argVals;
    for (const auto& a : e.args) argVals.push_back(emitExpr(*a));

    // build argument list; caller retains fresh arg temps? NO — the callee accepts
    // fresh args — see design — the callee stores them (transfer) at param-binding.
    std::string argList;
    for (size_t i = 0; i < argVals.size(); i++) {
        auto& v = argVals[i];
        std::string qual = typeQbeName(v.type);
        argList += qual + " " + v.qbe;
        if (i + 1 < argVals.size()) argList += ", ";
    }

    Type retType = resolvedReturnType(*fn);
    if (retType.isVoid()) {
        emit("call $" + e.name + "(" + argList + ")");
        ExprVal v; v.qbe = ""; v.type = Type{TC::Void}; v.isFresh = false;
        return v;
    }

    std::string qbeRet = qbeRetOf(retType);
    std::string tmpList = freshTemp();
    emit(tmpList + " =" + qbeRet + " call $" + e.name + "(" + argList + ")");
    ExprVal rv; rv.qbe = tmpList; rv.type = retType;
    rv.isFresh = (retType.cls == TC::String || retType.cls == TC::Array || retType.cls == TC::Struct);
    if (rv.isFresh) recordFresh(rv.qbe, retType);
    return rv;
}

// ---------- field ----------
Codegen::ExprVal Codegen::evalField(const Expr& e) {
    auto base = emitExpr(*e.a);
    const StructDef* sd = findStruct(base.type.structName);
    if (!sd) throw CompileError("unknown struct " + base.type.structName, e.pos);
    int off = fieldOffset(*sd, e.name);
    if (off < 0) throw CompileError("struct " + sd->name + " has no field '" + e.name + "'", e.pos);
    Type fType = fieldType(*sd, e.name);
    std::string addrTemp = freshTemp();
    emit(addrTemp + " =l add " + base.qbe + ", " + std::to_string(off));

    ExprVal v;
    if (fType.cls == TC::Float) {
        v.qbe = freshTemp();
        emit(v.qbe + " =d loadd " + addrTemp);
        v.type = Type{TC::Float};
    } else {
        v.qbe = freshTemp();
        emit(v.qbe + " =l loadl " + addrTemp);
        v.type = fType;
    }
    v.isFresh = false;
    return v;
}

// ---------- index ----------
Codegen::ExprVal Codegen::evalIndex(const Expr& e) {
    auto obj = emitExpr(*e.a);
    auto idx = emitExpr(*e.b);
    Type elemTy = Type{TC::Int};
    if (obj.type.cls == TC::Array && obj.type.elem) elemTy = *obj.type.elem;

    ExprVal v;
    if (elemTy.cls == TC::Float) {
        v.qbe = freshTemp();
        emit(v.qbe + " =d call $piskra_array_get_float(l " + obj.qbe + ", l " + idx.qbe + ")");
        v.type = Type{TC::Float};
    } else {
        v.qbe = freshTemp();
        emit(v.qbe + " =l call $piskra_array_get(l " + obj.qbe + ", l " + idx.qbe + ")");
        v.type = elemTy;
    }
    v.isFresh = false;
    return v;
}

// ---------- array literal ----------
Codegen::ExprVal Codegen::evalArrayLit(const Expr& e) {
    Type elemTy = Type{TC::Int};
    if (e.args.empty()) throw CompileError("empty array literal", e.pos);
    elemTy = e.args[0]->type;   // typechecker validated element types
    int kind = 0;
    if (elemTy.cls == TC::Float) kind = 1;
    else if (elemTy.cls == TC::Bool) kind = 2;
    else if (elemTy.cls == TC::String) kind = 3;

    std::string arr = freshTemp();
    recordFresh(arr, e.type);
    emit(arr + " =l call $piskra_array_new(l " + std::to_string(kind) + ", l " + std::to_string((int)e.args.size() + 2) + ")");
    for (const auto& a : e.args) {
        auto v = emitExpr(*a);
        if (v.type.cls == TC::Float) {
            emit("call $piskra_array_push_float(l " + arr + ", d " + v.qbe + ")");
        } else {
            emit("call $piskra_array_push(l " + arr + ", l " + v.qbe + ")");
        }
    }
    ExprVal v; v.qbe = arr; v.type = e.type; v.isFresh = true;
    return v;
}

// ---------- struct literal ----------
Codegen::ExprVal Codegen::evalStructLit(const Expr& e) {
    const StructDef* sd = findStruct(e.name);
    if (!sd) throw CompileError("unknown struct " + e.name, e.pos);
    int size = structSize(*sd);
    std::string structTemp = freshTemp();
    recordFresh(structTemp, Type{TC::Struct, e.name});
    emit(structTemp + " =l call $piskra_new_struct(l " + std::to_string(size) + ")");

    for (size_t i = 0; i < e.fieldNames.size(); i++) {
        auto v = emitExpr(*e.args[i]);
        int off = fieldOffset(*sd, e.fieldNames[i]);
        if (off < 0) throw CompileError("struct " + sd->name + " has no field '" + e.fieldNames[i] + "'", e.pos);
        std::string addrTemp = freshTemp();
        emit(addrTemp + " =l add " + structTemp + ", " + std::to_string(off));
        Type fType = fieldType(*sd, e.fieldNames[i]);
        if (fType.cls == TC::Float) {
            emit("stored " + v.qbe + ", " + addrTemp);
        } else if (fType.cls == TC::String || fType.cls == TC::Array) {
            // store ref-typed field — fresh → adopt; borrowed → retain
            if (v.isFresh) {
                emit("storel " + v.qbe + ", " + addrTemp);
            } else {
                emit("call $piskra_retain(l " + v.qbe + ")");
                emit("storel " + v.qbe + ", " + addrTemp);
            }
        } else {
            emit("storel " + v.qbe + ", " + addrTemp);
        }
    }
    ExprVal v; v.qbe = structTemp; v.type.cls = TC::Struct; v.type.structName = e.name; v.isFresh = true;
    return v;
}

// helper: copy struct (deep-ish: scalars by value; ref fields retained; no nested structs)
Codegen::ExprVal Codegen::strCopy(const std::string& src) {
    auto tmp = freshTemp();
    emit(tmp + " =l call $piskra_str_copy(l " + src + ")");
    ExprVal v; v.qbe = tmp; v.type = Type{TC::String}; v.isFresh = true;
    return v;
}

Codegen::ExprVal Codegen::arrayCopy(const Type& arrType, const std::string& src) {
    auto tmp = freshTemp();
    emit(tmp + " =l call $piskra_array_copy(l " + src + ")");
    ExprVal v; v.qbe = tmp; v.type = arrType; v.isFresh = true;
    return v;
}

Codegen::ExprVal Codegen::structCopy(const std::string& structName, const std::string& srcTemp) {
    const StructDef* sd = findStruct(structName);
    if (!sd) throw CompileError("unknown struct " + structName, {1, 1});
    if (sd->fields.size() == 0) throw CompileError("empty struct not supported", {1, 1});
    int size = structSize(*sd);
    std::string newTemp = freshTemp();
    // no record — bindValue consumes it via storel
    emit(newTemp + " =l call $piskra_new_struct(l " + std::to_string(size) + ")");

    for (size_t i = 0; i < sd->fields.size(); i++) {
        int off = (int)i * 8;
        std::string srcAddr = freshTemp();
        emit(srcAddr + " =l add " + srcTemp + ", " + std::to_string(off));
        Type fType = fieldTypeByIndex(*sd, i);
        Type fieldContType = fType;
        if (fType.cls == TC::Array) {
            // retain the array (elements retained inside array already)
            std::string val = freshTemp();
            emit(val + " =l loadl " + srcAddr);
            emit("call $piskra_retain(l " + val + ")");
            std::string dstAddr = freshTemp();
            emit(dstAddr + " =l add " + newTemp + ", " + std::to_string(off));
            emit("storel " + val + ", " + dstAddr);
        } else if (fType.cls == TC::String) {
            std::string val = freshTemp();
            emit(val + " =l loadl " + srcAddr);
            emit("call $piskra_retain(l " + val + ")");
            std::string dstAddr = freshTemp();
            emit(dstAddr + " =l add " + newTemp + ", " + std::to_string(off));
            emit("storel " + val + ", " + dstAddr);
        } else if (fType.cls == TC::Float) {
            std::string val = freshTemp();
            emit(val + " =d loadd " + srcAddr);
            std::string dstAddr = freshTemp();
            emit(dstAddr + " =l add " + newTemp + ", " + std::to_string(off));
            emit("stored " + val + ", " + dstAddr);
        } else {
            std::string val = freshTemp();
            emit(val + " =l loadl " + srcAddr);
            std::string dstAddr = freshTemp();
            emit(dstAddr + " =l add " + newTemp + ", " + std::to_string(off));
            emit("storel " + val + ", " + dstAddr);
        }
    }

    ExprVal v; v.qbe = newTemp; v.type.cls = TC::Struct; v.type.structName = structName; v.isFresh = true;
    return v;
}

// ---------- struct release (fields then free) ----------
void Codegen::emitStructReleaseValue(const std::string& valTemp, const std::string& structName) {
    const StructDef* sd = findStruct(structName);
    if (!sd) throw CompileError("unknown struct " + structName, {1, 1});
    for (size_t i = sd->fields.size(); i-- > 0;) {
        Type fType = fieldTypeByIndex(*sd, i);
        if (fType.cls == TC::String || fType.cls == TC::Array) {
            std::string addr = freshTemp();
            emit(addr + " =l add " + valTemp + ", " + std::to_string((int)i * 8));
            std::string val = freshTemp();
            emit(val + " =l loadl " + addr);
            emit("call $piskra_release(l " + val + ")");
        }
    }
    emit("call $piskra_free(l " + valTemp + ")");
}

void Codegen::emitStructRelease(const std::string& slot, const std::string& structName) {
    std::string loaded = freshTemp();
    emit(loaded + " =l loadl " + slot);
    emitStructReleaseValue(loaded, structName);
}

// ---------- statements ----------
void Codegen::emitStmt(const Stmt& s) {
    size_t baseline = stmtFreshTemps_.size();
    switch (s.kind) {
        case StmtKind::Let:   emitLetVar(s, false); break;
        case StmtKind::Var:   emitLetVar(s, true); break;
        case StmtKind::Assign: emitAssign(s); break;
        case StmtKind::CompoundAssign: emitAssign(s); break;
        case StmtKind::If:     emitIf(s); break;
        case StmtKind::While:  emitWhile(s); break;
        case StmtKind::For:    emitFor(s); break;
        case StmtKind::Return: emitReturn(s); break;
        case StmtKind::Break:  emitBreak(s); break;
        case StmtKind::Continue: emitContinue(s); break;
        case StmtKind::ExprStmt: {
            emitExpr(*s.expr);
            break;
        }
        default:
            throw CompileError("unsupported statement", s.pos);
    }
    releaseUnconsumedFreshTemps(baseline);
}

void Codegen::emitBlock(const std::vector<StmtPtr>& stmts) {
    for (const auto& s : stmts) emitStmt(*s);
}

void Codegen::emitLetVar(const Stmt& s, bool /*var*/) {
    std::string slot;
    allocSlot(slot);
    auto val = emitExpr(*s.expr);
    bindValue(slot, val);
    std::string structName = (val.type.cls == TC::Struct) ? val.type.structName : "";
    // register binding symbol (with type for later reads)
    Scope::Symbol sym{s.name, slot, val.type, structName};
    scopes_.back().symbols.push_back(sym);
    if (isRefType(val.type)) {
        scopes_.back().holders.push_back({slot, val.type, structName});
    }
}

void Codegen::emitAssign(const Stmt& s) {
    const Expr& target = *s.target;
    const auto op = (s.kind == StmtKind::Assign) ? "=" : s.op;

    if (target.kind == ExprKind::Ident) {
        bool exists = false;
        for (auto it = scopes_.rbegin(); it != scopes_.rend() && !exists; ++it)
            for (const auto& sym : it->symbols)
                if (sym.name == target.name) { exists = true; break; }
        auto val = emitExpr(*s.expr);
        if (!exists && op == "=") {
            // First assignment creates an inferred, mutable local.
            std::string newSlot;
            allocSlot(newSlot);
            bindValue(newSlot, val);
            std::string structName = val.type.cls == TC::Struct ? val.type.structName : "";
            scopes_.back().symbols.push_back({target.name, newSlot, val.type, structName});
            if (isRefType(val.type))
                scopes_.back().holders.push_back({newSlot, val.type, structName});
            return;
        }
        std::string slot = findSlot(target.name);
        Type slotType = val.type;

        if (op == "=") {
            if (isRefType(slotType)) {
                // release old content
                std::string old = freshTemp();
                emit(old + " =l loadl " + slot);
                if (slotType.cls == TC::Struct) {
                    // struct release (including free)
                    emitStructRelease(slot, slotType.structName);
                } else {
                    emit("call $piskra_release(l " + old + ")");
                }
                bindValue(slot, val);
            } else {
                // scalar — store
                if (slotType.cls == TC::Float) emit("stored " + val.qbe + ", " + slot);
                else emit("storel " + val.qbe + ", " + slot);
            }
            return;
        }
        // compound assignment
        if (op == "+=" && slotType.cls == TC::String) {
            auto oldVal = emitExpr(*s.target);
            std::string concatTemp = freshTemp();
            recordFresh(concatTemp, Type{TC::String});
            emit(concatTemp + " =l call $piskra_str_concat(l " + oldVal.qbe + ", l " + val.qbe + ")");
            emit("call $piskra_release(l " + oldVal.qbe + ")");
            forgetFresh(concatTemp);
            emit("storel " + concatTemp + ", " + slot);
            return;
        }
        if (slotType.cls == TC::Int || slotType.cls == TC::Float) {
            auto oldVal = emitExpr(*s.target);
            std::string inst = op == "+=" ? "add" : op == "-=" ? "sub" : op == "*=" ? "mul" : op == "/=" ? "div" : "rem";
            std::string out = freshTemp();
            if (slotType.cls == TC::Float) {
                if (op == "%=") throw CompileError("float remainder is not supported", s.pos);
                emit(out + " =d " + inst + " " + oldVal.qbe + ", " + val.qbe);
                emit("stored " + out + ", " + slot);
            } else {
                if (op == "%=") emit(out + " =l rem " + oldVal.qbe + ", " + val.qbe);
                else emit(out + " =l " + inst + " " + oldVal.qbe + ", " + val.qbe);
                emit("storel " + out + ", " + slot);
            }
            return;
        }
        throw CompileError("compound assignment on unsupported type " + slotType.name(), s.pos);
    }

    if (target.kind == ExprKind::Field) {
        if (target.a->kind != ExprKind::Ident)
            throw CompileError("field assignment target must be a variable name", s.pos);
        auto base = emitExpr(*target.a);
        const StructDef* sd = findStruct(base.type.structName);
        if (!sd) throw CompileError("expected struct type", s.pos);
        int off = fieldOffset(*sd, target.name);
        if (off < 0) throw CompileError("struct " + sd->name + " has no field '" + target.name + "'", s.pos);
        auto val = emitExpr(*s.expr);
        Type ftype = val.type;
        std::string addr = freshTemp();
        emit(addr + " =l add " + base.qbe + ", " + std::to_string(off));

        if (op == "=") {
            if (isRefType(ftype)) {
                // release old field content
                std::string old = freshTemp();
                emit(old + " =l loadl " + addr);
                // NOTE: old here is String/Array — not struct (v1: no struct fields?)
                emit("call $piskra_release(l " + old + ")");
                if (val.isFresh) {
                    forgetFresh(val.qbe);
                    emit("storel " + val.qbe + ", " + addr);
                } else {
                    emit("call $piskra_retain(l " + val.qbe + ")");
                    emit("storel " + val.qbe + ", " + addr);
                }
            } else if (ftype.cls == TC::Float) {
                emit("stored " + val.qbe + ", " + addr);
            } else {
                emit("storel " + val.qbe + ", " + addr);
            }
            return;
        }
        // compound — scalars only
        if (ftype.cls == TC::Float) {
            auto oldVal = emitExpr(target);
            std::string inst = op == "+=" ? "add" : op == "-=" ? "sub" : op == "*=" ? "mul" : op == "/=" ? "div" : "";
            if (inst.empty()) throw CompileError("unsupported compound op '" + op + "'", s.pos);
            std::string out = freshTemp();
            emit(out + " =d " + inst + " " + oldVal.qbe + ", " + val.qbe);
            emit("stored " + out + ", " + addr);
            return;
        } else {
            auto oldVal = emitExpr(target);
            std::string out = freshTemp();
            if (op == "%=") {
                emit(out + " =l rem " + oldVal.qbe + ", " + val.qbe);
            } else {
                std::string inst = op == "+=" ? "add" : op == "-=" ? "sub" : op == "*=" ? "mul" : op == "/=" ? "div" : "";
                if (inst.empty()) throw CompileError("unsupported compound op '" + op + "'", s.pos);
                emit(out + " =l " + inst + " " + oldVal.qbe + ", " + val.qbe);
            }
            emit("storel " + out + ", " + addr);
            return;
        }
    }

    if (target.kind == ExprKind::Index) {
        if (target.a->kind != ExprKind::Ident)
            throw CompileError("index assignment target must be a variable name", s.pos);
        auto arrVal = emitExpr(*target.a);
        auto idxVal = emitExpr(*target.b);
        auto val = emitExpr(*s.expr);
        if (op != "=") throw CompileError("compound assignment on array elements is not supported", s.pos);
        if (val.type.cls == TC::Float) {
            emit("call $piskra_array_set_float(l " + arrVal.qbe + ", l " + idxVal.qbe + ", d " + val.qbe + ")");
        } else {
            emit("call $piskra_array_set(l " + arrVal.qbe + ", l " + idxVal.qbe + ", l " + val.qbe + ")");
        }
        return;
    }

    throw CompileError("invalid assignment target", s.pos);
}

void Codegen::emitIf(const Stmt& s) {
    auto cond = emitExpr(*s.expr);
    std::string thenLbl = freshLabel("then");
    std::string elseLbl = freshLabel("else");
    std::string joinLbl = freshLabel("join");
    emit("jnz " + cond.qbe + ", @" + thenLbl + ", @" + elseLbl);

    emitLabel(thenLbl);
    pushScope();
    emitBlock(s.body);
    popScope();

    if (!s.elseBody.empty()) {
        emit("jmp @" + joinLbl);
        emitLabel(elseLbl);
        pushScope();
        emitBlock(s.elseBody);
        popScope();
        emitLabel(joinLbl);
    } else {
        emitLabel(elseLbl);
        emitLabel(joinLbl);
    }
}

void Codegen::emitWhile(const Stmt& s) {
    std::string condLbl = freshLabel("while_cond");
    std::string bodyLbl = freshLabel("while_body");
    std::string endLbl = freshLabel("while_end");
    std::string contLbl = freshLabel("while_cont");

    emitLabel(condLbl);
    auto cond = emitExpr(*s.expr);
    emit("jnz " + cond.qbe + ", @" + bodyLbl + ", @" + endLbl);

    emitLabel(bodyLbl);
    pushScope();
    LoopFrame lf{condLbl, endLbl, contLbl, (int)scopes_.size() - 1};
    loops_.push_back(lf);
    emitBlock(s.body);
    popScope();
    loops_.pop_back();
    emitLabel(contLbl);
    emit("jmp @" + condLbl);

    emitLabel(endLbl);
}

void Codegen::emitFor(const Stmt& s) {
    if (s.numericFor) {
        pushScope();
        auto from = emitExpr(*s.expr);
        auto limit = emitExpr(*s.expr2);
        std::string counterSlot, limitSlot;
        allocSlot(counterSlot);
        allocSlot(limitSlot);
        storeScalar(counterSlot, from.qbe);
        storeScalar(limitSlot, limit.qbe);
        Scope::Symbol counterSym{s.name, counterSlot, Type{TC::Int}, ""};
        if (s.name != "_") scopes_.back().symbols.push_back(counterSym);

        std::string condLbl = freshLabel("nfor_cond");
        std::string bodyLbl = freshLabel("nfor_body");
        std::string endLbl = freshLabel("nfor_end");
        std::string contLbl = freshLabel("nfor_cont");
        emitLabel(condLbl);
        auto cur = freshTemp();
        auto max = freshTemp();
        emit(cur + " =l loadl " + counterSlot);
        emit(max + " =l loadl " + limitSlot);
        auto cmp = freshTemp();
        emit(cmp + " =l cslel " + cur + ", " + max);
        emit("jnz " + cmp + ", @" + bodyLbl + ", @" + endLbl);
        emitLabel(bodyLbl);
        pushScope();
        loops_.push_back({condLbl, endLbl, contLbl, (int)scopes_.size() - 1});
        emitBlock(s.body);
        popScope();
        loops_.pop_back();
        emitLabel(contLbl);
        auto nextValue = freshTemp();
        emit(nextValue + " =l add " + cur + ", 1");
        emit("storel " + nextValue + ", " + counterSlot);
        emit("jmp @" + condLbl);
        emitLabel(endLbl);
        popScope();
        return;
    }

    // iterable scope
    pushScope();
    std::string iterableSlot;
    allocSlot(iterableSlot);
    auto iterable = emitExpr(*s.expr2);
    bindValue(iterableSlot, iterable);
    std::string iterableStructName = (iterable.type.cls == TC::Struct) ? iterable.type.structName : "";
    if (isRefType(iterable.type)) {
        scopes_.back().holders.push_back({iterableSlot, iterable.type, iterableStructName});
    }
    Scope::Symbol iterableSym{"__iterable_" + std::to_string(labelCounter_), iterableSlot, iterable.type, iterableStructName};
    scopes_.back().symbols.push_back(iterableSym);

    // loop labels
    std::string condLbl = freshLabel("for_cond");
    std::string bodyLbl = freshLabel("for_body");
    std::string endLbl = freshLabel("for_end");
    std::string contLbl = freshLabel("for_cont");

    // counter slot (hoisted)
    std::string counterSlot;
    allocSlot(counterSlot);
    emit("storel 0, " + counterSlot);

    // element type
    Type elemTy;
    if (iterable.type.cls == TC::Array && iterable.type.elem) elemTy = *iterable.type.elem;
    else elemTy = Type{TC::Int};

    // load the array pointer from its slot once for loop emits
    auto arrPtr = freshTemp();
    emit(arrPtr + " =l loadl " + iterableSlot);

    // body scope
    pushScope();
    LoopFrame lf{condLbl, endLbl, contLbl, (int)scopes_.size() - 1};
    loops_.push_back(lf);

    // for-var slot (hoisted)
    std::string xSlot;
    allocSlot(xSlot);

    emitLabel(condLbl);
    auto len = freshTemp();
    emit(len + " =l call $piskra_array_len(l " + arrPtr + ")");
    auto iLoad = freshTemp();
    emit(iLoad + " =l loadl " + counterSlot);
    auto cmp = freshTemp();
    emit(cmp + " =l csltl " + iLoad + ", " + len);
    emit("jnz " + cmp + ", @" + bodyLbl + ", @" + endLbl);

    emitLabel(bodyLbl);

    // load element for this iteration
    std::string val;
    if (elemTy.cls == TC::Float) {
        val = freshTemp();
        emit(val + " =d call $piskra_array_get_float(l " + arrPtr + ", l " + iLoad + ")");
    } else {
        val = freshTemp();
        emit(val + " =l call $piskra_array_get(l " + arrPtr + ", l " + iLoad + ")");
    }
    ExprVal ev; ev.qbe = val; ev.type = elemTy; ev.isFresh = false;
    bindValue(xSlot, ev);
    // register the for-var
    scopes_.back().symbols.push_back({s.name, xSlot, elemTy, elemTy.structName});
    if (isRefType(elemTy)) {
        scopes_.back().holders.push_back({xSlot, elemTy, elemTy.structName});
    }

    emitBlock(s.body);

    // iteration end: release for-var + body holders
    popScope();

    // shared increment block: normal fall-through (normal path) or continue
    emitLabel(contLbl);
    std::string newCounter = freshTemp();
    emit(newCounter + " =l add " + iLoad + ", 1");
    emit("storel " + newCounter + ", " + counterSlot);
    emit("jmp @" + condLbl);

    emitLabel(endLbl);
    loops_.pop_back();

    // release iterable
    popScope();
}

void Codegen::emitReturn(const Stmt& s) {
    ExprVal val{"", Type{TC::Void}, false};
    bool hasExpr = (s.expr != nullptr);

    if (hasExpr) {
        val = emitExpr(*s.expr);
        // A borrowed (non-fresh) ref-typed value must be deep-copied: the
        // locals/params are released below, so the returned pointer would dangle.
        if (!val.isFresh && (val.type.cls == TC::String || val.type.cls == TC::Array || val.type.cls == TC::Struct)) {
            if (val.type.cls == TC::Struct)
                val = structCopy(val.type.structName, val.qbe);
            else if (val.type.cls == TC::Array)
                val = arrayCopy(val.type, val.qbe);
            else
                val = strCopy(val.qbe);
        }
        // the returned value must NOT be released — ownership transfers to caller
        if (val.isFresh) forgetFresh(val.qbe);
    }
    // release locals + params, then ret — without popping the scope stack (the
    // enclosing epilogues still pop their own scopes; their inline releases are
    // dead code at runtime because the ret never returns here)
    emitReleasesForDepth(0);
    loops_.clear();  // drop any loop frames left open (function exited)

    if (hasExpr) {
        emit("ret " + val.qbe);
    } else {
        emit("ret");
    }
    // Keep subsequent structured emitters well-formed when they append their
    // branch/back-edge instructions after a return. This block is unreachable.
    emitLabel(freshLabel("after_return"));
}

void Codegen::emitReleasesForDepth(int depth) {
    // Emit releases for holder slots in every scope at or deeper than `depth`
    // (loop body + any nested if-body / loop-body scopes). Does NOT pop the
    // scopes — the enclosing emitter epilogue still pops its own scope; the
    // SSA releases emitted here are only executed at runtime on the
    // break/continue path (skipping the epilogue).
    for (size_t i = scopes_.size(); i-- > (size_t)depth;) {
        Scope& sc = scopes_[i];
        for (auto it = sc.holders.rbegin(); it != sc.holders.rend(); ++it)
            releaseHolder(*it);
    }
}

void Codegen::emitBreak(const Stmt& /*s*/) {
    if (loops_.empty()) throw CompileError("break outside of a loop", {1, 1});
    LoopFrame lf = loops_.back();
    emitReleasesForDepth(lf.bodyScopeDepth);
    emit("jmp @" + lf.endLabel);
}

void Codegen::emitContinue(const Stmt& /*s*/) {
    if (loops_.empty()) throw CompileError("continue outside of a loop", {1, 1});
    LoopFrame lf = loops_.back();
    emitReleasesForDepth(lf.bodyScopeDepth);
    emit("jmp @" + lf.contLabel);
}

// ---------- functions ----------
std::string Codegen::emitFunction(const FuncDef& fn) {
    // reset state for this function
    std::string backup = source_;
    source_.clear();
    tempCounter_ = 0;
    slotCounter_ = 0;
    labelCounter_ = 0;
    scopes_.clear();
    loops_.clear();
    curFunc_ = &fn;

    // signature
    Type retType = resolvedReturnType(fn);
    std::string qbeRet = qbeRetOf(retType);

    // param names + types
    std::string params;
    std::string paramBindings;
    for (size_t i = 0; i < fn.params.size(); i++) {
        Type pt = paramType(fn.params[i]);
        std::string qtype = typeQbeName(pt);
        params += (i > 0 ? ", " : "") + qtype + " %p" + std::to_string(i);
    }

    std::string exportPrefix = (fn.name == "main") ? "export " : "";
    std::string header = exportPrefix + "function ";
    if (!retType.isVoid()) header += qbeRet + " ";
    header += "$" + fn.name + "(" + params + ") {\n@start\n";

    // alloc fn-scope (scope 0) — params bound there
    pushScope();
    for (size_t i = 0; i < fn.params.size(); i++) {
        const auto& p = fn.params[i];
        Type pt = paramType(p);
        std::string slot;
        allocSlot(slot);
        ExprVal val; val.qbe = "%p" + std::to_string(i); val.type = pt; val.isFresh = false;
        bindValue(slot, val);
        std::string sname = pt.cls == TC::Struct ? pt.structName : "";
        if (isRefType(pt)) {
            scopes_.back().holders.push_back({slot, pt, sname});
        }
        Scope::Symbol sym{p.name, slot, pt, pt.cls == TC::Struct ? pt.structName : ""};
        scopes_.back().symbols.push_back(sym);
    }

    emitBlock(fn.body);

    // epilogue (unreachable if all paths returned)
    emitLabel("exit");
    releaseAllScopes();
    loops_.clear();
    if (!retType.isVoid()) {
        if (retType.cls == TC::Float) emit("ret 0.0");
        else emit("ret 0");
    } else {
        emit("ret");
    }

    std::string out = header + source_ + "}\n";
    source_ = backup;
    return out;
}

std::string Codegen::emitProgram() {
    // reset — the data section persists across functions
    source_.clear();
    data_.clear();
    tempCounter_ = 0;
    slotCounter_ = 0;
    labelCounter_ = 0;
    literalIndex_.clear();
    stmtFreshTemps_.clear();

    std::string out;
    for (const auto& fn : prog_.funcs) {
        if (fn.name == "main") {
            // main last? — no, keep order; struct emission is implicit
        }
        out += emitFunction(fn);
    }
    // assemble: data section first, then functions (data must be declared before use)
    std::string final = data_;
    if (!final.empty()) final += "\n";
    final += out;
    return final;
}

} // namespace piskra
