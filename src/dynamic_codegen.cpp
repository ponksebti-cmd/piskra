#include "dynamic_codegen.h"
#include <functional>
#include <sstream>

namespace piskra {
static std::string referenceFlags(const FuncDef& fn) { std::string flags; for (const auto& p : fn.params) flags.push_back(p.byReference ? '1' : '0'); return flags; }
std::string DynamicCodegen::temp() { return "%t" + std::to_string(temp_++); }
std::string DynamicCodegen::label(const std::string& prefix) { return prefix + "_" + std::to_string(label_++); }
void DynamicCodegen::emit(const std::string& line) { code_ += "\t" + line + "\n"; }
void DynamicCodegen::emitLabel(const std::string& name) { code_ += "@" + name + "\n"; }

std::string DynamicCodegen::dataString(const std::string& text) {
    auto found = strings_.find(text);
    if (found != strings_.end()) return "$str_" + std::to_string(found->second);
    int id = stringCounter_++;
    strings_[text] = id;
    data_ += "data $str_" + std::to_string(id) + " = { ";
    for (unsigned char c : text) data_ += "b " + std::to_string((unsigned int)c) + ", ";
    data_ += "b 0 }\n";
    return "$str_" + std::to_string(id);
}

void DynamicCodegen::collectExpr(const Expr& e) {
    if (e.kind == ExprKind::FunctionLit && e.function && !functionIds_.count(e.function.get())) {
        int id = static_cast<int>(functions_.size());
        functionIds_[e.function.get()] = id;
        functions_.push_back(e.function.get());
        collectStmts(e.function->body);
    }
    if (e.a) collectExpr(*e.a);
    if (e.b) collectExpr(*e.b);
    for (const auto& a : e.args) if (a) collectExpr(*a);
    for (const auto& clause : e.comprehension) {
        if (clause.iterable) collectExpr(*clause.iterable);
        for (const auto& filter : clause.filters) if (filter) collectExpr(*filter);
    }
    for (const auto& p : e.strParts) if (p.expr) collectExpr(*p.expr);
}
void DynamicCodegen::collectStmts(const std::vector<StmtPtr>& stmts) {
    for (const auto& s : stmts) {
        if (s->expr) collectExpr(*s->expr);
        if (s->expr2) collectExpr(*s->expr2);
        if (s->target) collectExpr(*s->target);
        collectStmts(s->body);
        collectStmts(s->elseBody);
    }
}
void DynamicCodegen::collectFunctions() {
    for (const auto& fn : program_.funcs) {
        int id = static_cast<int>(functions_.size());
        functionIds_[&fn] = id;
        functions_.push_back(&fn);
    }
    for (const auto& fn : program_.funcs) collectStmts(fn.body);
}

std::string DynamicCodegen::argVector(const std::vector<std::string>& args) {
    if (args.empty()) return "0";
    std::string slots = temp();
    emit(slots + " =l alloc8 " + std::to_string(args.size() * 8));
    for (size_t i = 0; i < args.size(); ++i) {
        std::string addr = temp();
        emit(addr + " =l add " + slots + ", " + std::to_string(i * 8));
        emit("storel " + args[i] + ", " + addr);
    }
    return slots;
}

bool DynamicCodegen::isNativeIntExpr(const Expr& e) const {
    if (e.kind == ExprKind::IntLit) return true;
    if (e.kind == ExprKind::Ident) return nativeIntVars_.count(e.name) != 0;
    if (e.kind == ExprKind::Paren) return isNativeIntExpr(*e.a);
    if (e.kind == ExprKind::Unary) return (e.op == "-" || e.op == "~") && isNativeIntExpr(*e.a);
    if (e.kind != ExprKind::Binary) return false;
    if (e.op != "+" && e.op != "-" && e.op != "*" && e.op != "%" &&
        e.op != "&" && e.op != "|" && e.op != "^" && e.op != "<<" && e.op != ">>") return false;
    return isNativeIntExpr(*e.a) && isNativeIntExpr(*e.b);
}

bool DynamicCodegen::isNativeBoolExpr(const Expr& e) const {
    if (e.kind != ExprKind::Binary || (e.op != "==" && e.op != "!=" && e.op != "<" &&
        e.op != "<=" && e.op != ">" && e.op != ">=")) return false;
    return isNativeIntExpr(*e.a) && isNativeIntExpr(*e.b);
}

std::string DynamicCodegen::nativeIntExpr(const Expr& e) {
    if (e.kind == ExprKind::Paren) return nativeIntExpr(*e.a);
    if (e.kind == ExprKind::IntLit) {
        std::string value = temp(); emit(value + " =l copy " + std::to_string(e.intVal)); return value;
    }
    if (e.kind == ExprKind::Ident) {
        std::string value = temp(); emit(value + " =l loadl " + nativeIntSlots_.at(e.name)); return value;
    }
    if (e.kind == ExprKind::Unary) {
        std::string operand = nativeIntExpr(*e.a), value = temp();
        if (e.op == "-") emit(value + " =l sub 0, " + operand);
        else emit(value + " =l xor " + operand + ", -1");
        return value;
    }
    std::string left = nativeIntExpr(*e.a), right = nativeIntExpr(*e.b), value = temp();
    const std::string op = e.op == "+" ? "add" : e.op == "-" ? "sub" : e.op == "*" ? "mul" :
                           e.op == "%" ? "rem" : e.op == "&" ? "and" : e.op == "|" ? "or" :
                           e.op == "^" ? "xor" : e.op == "<<" ? "shl" : "shr";
    emit(value + " =l " + op + " " + left + ", " + right);
    return value;
}

std::string DynamicCodegen::nativeBoolExpr(const Expr& e) {
    std::string left = nativeIntExpr(*e.a), right = nativeIntExpr(*e.b), value = temp();
    const std::string op = e.op == "==" ? "ceql" : e.op == "!=" ? "cnel" : e.op == "<" ? "csltl" :
                           e.op == "<=" ? "cslel" : e.op == ">" ? "csgtl" : "csgel";
    emit(value + " =l " + op + " " + left + ", " + right);
    return value;
}

void DynamicCodegen::discoverNativeIntLocals(const FuncDef& fn) {
    // Keep proven integer-only locals unboxed in QBE slots. The scan rejects
    // captures, global reflection, asynchronous access, shadowing, and any
    // assignment that could change the value type; those cases use PValue.
    nativeIntVars_.clear(); nativeIntSlots_.clear();
    auto integerSeed = [](const Expr& e) {
        return e.kind == ExprKind::IntLit || (e.kind == ExprKind::Unary && e.op == "-" && e.a && e.a->kind == ExprKind::IntLit);
    };
    for (const auto& stmt : fn.body)
        if (stmt->kind == StmtKind::Assign && stmt->target && stmt->target->kind == ExprKind::Ident &&
            stmt->expr && integerSeed(*stmt->expr)) nativeIntVars_.insert(stmt->target->name);

    static const std::set<std::string> builtins = {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"};
    for (const auto& param : fn.params) nativeIntVars_.erase(param.name);
    for (const auto& builtin : builtins) nativeIntVars_.erase(builtin);
    for (const auto& function : program_.funcs) nativeIntVars_.erase(function.name);

    bool observesEnvironment = false;
    std::function<void(const Expr&, const FuncDef&, bool)> visitExpr;
    std::function<void(const std::vector<StmtPtr>&, const FuncDef&, bool)> visitStmts;
    visitExpr = [&](const Expr& e, const FuncDef& owner, bool inClosure) {
        if ((e.kind == ExprKind::Ident && e.name == "globals") ||
            (e.kind == ExprKind::Call && e.name == "globals")) observesEnvironment = true;
        if (e.kind == ExprKind::Ident) {
            if ((&owner != &fn || inClosure) && nativeIntVars_.count(e.name)) nativeIntVars_.erase(e.name);
        }
        if (e.kind == ExprKind::Unary && (e.op == "spawn" || e.op == "parallel")) observesEnvironment = true;
        if (e.kind == ExprKind::Call && e.a && e.a->kind == ExprKind::Field &&
            e.a->a && e.a->a->kind == ExprKind::Ident) nativeIntVars_.erase(e.a->a->name);
        for (const auto& clause : e.comprehension)
            for (const auto& target : clause.targets) nativeIntVars_.erase(target);
        if (e.a) visitExpr(*e.a, owner, inClosure);
        if (e.b) visitExpr(*e.b, owner, inClosure);
        for (const auto& arg : e.args) if (arg) visitExpr(*arg, owner, inClosure);
        for (const auto& clause : e.comprehension) {
            if (clause.iterable) visitExpr(*clause.iterable, owner, inClosure);
            for (const auto& filter : clause.filters) if (filter) visitExpr(*filter, owner, inClosure);
        }
        for (const auto& part : e.strParts) if (part.expr) visitExpr(*part.expr, owner, inClosure);
        if (e.function) visitStmts(e.function->body, owner, true);
    };
    visitStmts = [&](const std::vector<StmtPtr>& stmts, const FuncDef& owner, bool inClosure) {
        for (const auto& stmt : stmts) {
            if (stmt->kind == StmtKind::For) {
                nativeIntVars_.erase(stmt->name);
                if (!stmt->name2.empty()) nativeIntVars_.erase(stmt->name2);
            }
            if (stmt->kind == StmtKind::Destructure)
                for (const auto& name : stmt->names) nativeIntVars_.erase(name);
            if (stmt->expr) visitExpr(*stmt->expr, owner, inClosure);
            if (stmt->expr2) visitExpr(*stmt->expr2, owner, inClosure);
            if (stmt->target) visitExpr(*stmt->target, owner, inClosure);
            visitStmts(stmt->body, owner, inClosure);
            visitStmts(stmt->elseBody, owner, inClosure);
        }
    };
    for (const auto& function : program_.funcs) visitStmts(function.body, function, false);
    if (observesEnvironment) { nativeIntVars_.clear(); return; }

    bool changed = true;
    while (changed) {
        const size_t oldSize = nativeIntVars_.size();
        std::function<void(const std::vector<StmtPtr>&)> validateWrites;
        validateWrites = [&](const std::vector<StmtPtr>& stmts) {
            for (const auto& stmt : stmts) {
                if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                    stmt->target && stmt->target->kind == ExprKind::Ident && nativeIntVars_.count(stmt->target->name)) {
                    const bool allowedCompound = stmt->kind == StmtKind::Assign || stmt->op == "+=" || stmt->op == "-=" ||
                        stmt->op == "*=" || stmt->op == "%=" || stmt->op == "&=" || stmt->op == "|=" ||
                        stmt->op == "^=" || stmt->op == "<<=" || stmt->op == ">>=";
                    if (!allowedCompound || !stmt->expr || !isNativeIntExpr(*stmt->expr)) nativeIntVars_.erase(stmt->target->name);
                }
                validateWrites(stmt->body); validateWrites(stmt->elseBody);
            }
        };
        validateWrites(fn.body);
        changed = nativeIntVars_.size() != oldSize;
    }
    if (nativeIntVars_.empty()) return;

    std::set<std::string> initialized;
    std::function<bool(const Expr&, const std::set<std::string>&)> readsUninitialized;
    std::function<bool(const std::vector<StmtPtr>&, std::set<std::string>&)> validateOrder;
    readsUninitialized = [&](const Expr& e, const std::set<std::string>& ready) {
        if (e.kind == ExprKind::Ident && nativeIntVars_.count(e.name) && !ready.count(e.name)) return true;
        if (e.a && readsUninitialized(*e.a, ready)) return true;
        if (e.b && readsUninitialized(*e.b, ready)) return true;
        for (const auto& arg : e.args) if (arg && readsUninitialized(*arg, ready)) return true;
        for (const auto& clause : e.comprehension) {
            if (clause.iterable && readsUninitialized(*clause.iterable, ready)) return true;
            for (const auto& filter : clause.filters) if (filter && readsUninitialized(*filter, ready)) return true;
        }
        for (const auto& part : e.strParts) if (part.expr && readsUninitialized(*part.expr, ready)) return true;
        return false;
    };
    validateOrder = [&](const std::vector<StmtPtr>& stmts, std::set<std::string>& ready) {
        for (const auto& stmt : stmts) {
            if (stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) {
                const bool nativeTarget = stmt->target && stmt->target->kind == ExprKind::Ident && nativeIntVars_.count(stmt->target->name);
                if ((nativeTarget && stmt->kind == StmtKind::CompoundAssign && !ready.count(stmt->target->name)) ||
                    (stmt->expr && readsUninitialized(*stmt->expr, ready))) return false;
                if (nativeTarget) ready.insert(stmt->target->name);
            } else if (stmt->kind == StmtKind::If) {
                if (readsUninitialized(*stmt->expr, ready)) return false;
                auto yes = ready, no = ready;
                if (!validateOrder(stmt->body, yes) || !validateOrder(stmt->elseBody, no)) return false;
                std::set<std::string> merged;
                for (const auto& name : yes) if (no.count(name)) merged.insert(name);
                ready.swap(merged);
            } else if (stmt->kind == StmtKind::While) {
                if (readsUninitialized(*stmt->expr, ready)) return false;
                auto body = ready;
                if (!validateOrder(stmt->body, body)) return false;
            } else {
                if (stmt->expr && readsUninitialized(*stmt->expr, ready)) return false;
                if (stmt->expr2 && readsUninitialized(*stmt->expr2, ready)) return false;
                auto body = ready;
                if (!validateOrder(stmt->body, body)) return false;
                auto alternate = ready;
                if (!validateOrder(stmt->elseBody, alternate)) return false;
            }
        }
        return true;
    };
    if (!validateOrder(fn.body, initialized)) { nativeIntVars_.clear(); return; }
}

bool DynamicCodegen::needsChildEnvironment(const std::vector<StmtPtr>& stmts) const {
    for (const auto& stmt : stmts) {
        if (stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) {
            if (!stmt->target || stmt->target->kind != ExprKind::Ident || !nativeIntVars_.count(stmt->target->name)) return true;
        } else if (stmt->kind == StmtKind::Destructure || stmt->kind == StmtKind::For) return true;
    }
    return false;
}

std::string DynamicCodegen::comprehension(const Expr& e, const std::string& env) {
    const bool dictionary = e.kind == ExprKind::DictComp;
    const std::string result = temp();
    emit(result + (dictionary ? " =l call $p_map()" : " =l call $p_list()"));
    std::function<void(size_t, const std::string&)> emitClause;
    emitClause = [&](size_t clauseIndex, const std::string& outerEnv) {
        const ComprehensionClause& clause = e.comprehension[clauseIndex];
        const std::string sequence = expr(*clause.iterable, outerEnv);
        const std::string indexSlot = temp(), zero = temp();
        emit(indexSlot + " =l alloc8 8"); emit(zero + " =l copy 0"); emit("storel " + zero + ", " + indexSlot);
        const std::string condition = label("comp_cond"), body = label("comp_body"),
                           next = label("comp_next"), end = label("comp_end");
        emit("jmp @" + condition); emitLabel(condition);
        const std::string index = temp(), count = temp(), inBounds = temp();
        emit(index + " =l loadl " + indexSlot);
        emit(count + " =l call $p_iter_count(l " + sequence + ")");
        emit(inBounds + " =l csltl " + index + ", " + count);
        emit("jnz " + inBounds + ", @" + body + ", @" + end); emitLabel(body);
        const std::string child = temp(); emit(child + " =l call $p_env_new(l " + outerEnv + ")");
        if (clause.targets.size() == 1) {
            const std::string value = temp();
            emit(value + " =l call $p_iter_value(l " + sequence + ", l " + index + ")");
            emit("call $p_env_define(l " + child + ", l " + dataString(clause.targets[0]) + ", l " + value + ")");
        } else {
            for (size_t target = 0; target < clause.targets.size(); ++target) {
                const std::string value = temp();
                emit(value + " =l call $p_iter_unpack(l " + sequence + ", l " + index + ", l " + std::to_string(target) + ")");
                emit("call $p_env_define(l " + child + ", l " + dataString(clause.targets[target]) + ", l " + value + ")");
            }
        }
        std::string accepted = label("comp_accept");
        for (const auto& filter : clause.filters) {
            const std::string value = expr(*filter, child), truth = temp(), passed = label("comp_filter_pass");
            emit(truth + " =l call $p_truthy(l " + value + ")");
            emit("jnz " + truth + ", @" + passed + ", @" + next); emitLabel(passed);
        }
        emitLabel(accepted);
        if (clauseIndex + 1 < e.comprehension.size()) {
            emitClause(clauseIndex + 1, child);
        } else if (dictionary) {
            const std::string key = expr(*e.a, child), value = expr(*e.b, child);
            emit("call $p_index_set(l " + result + ", l " + key + ", l " + value + ")");
        } else {
            const std::string value = expr(*e.a, child);
            emit("call $p_list_add(l " + result + ", l " + value + ")");
        }
        emit("jmp @" + next); emitLabel(next);
        const std::string incremented = temp();
        emit(incremented + " =l add " + index + ", 1");
        emit("storel " + incremented + ", " + indexSlot);
        emit("jmp @" + condition); emitLabel(end);
    };
    if (!e.comprehension.empty()) emitClause(0, env);
    return result;
}

std::string DynamicCodegen::expr(const Expr& e, const std::string& env) {
    std::string out = temp();
    switch (e.kind) {
        case ExprKind::IntLit:
            emit(out + " =l call $p_int(l " + std::to_string(e.intVal) + ")"); return out;
        case ExprKind::FloatLit: {
            std::ostringstream n; n.precision(17); n << e.floatVal;
            emit(out + " =l call $p_float(d d_" + n.str() + ")"); return out;
        }
        case ExprKind::BoolLit:
            emit(out + std::string(" =l call $p_bool(l ") + (e.boolVal ? "1)" : "0)")); return out;
        case ExprKind::NilLit:
            emit(out + " =l call $p_nil()"); return out;
        case ExprKind::StringLit: {
            std::string combined;
            bool first = true;
            for (const auto& part : e.strParts) {
                std::string piece;
                if (part.expr) {
                    std::string value = expr(*part.expr, env);
                    piece = temp(); emit(piece + " =l call $p_to_string(l " + value + ")");
                } else {
                    piece = temp(); emit(piece + " =l call $p_string(l " + dataString(part.text) + ")");
                }
                if (first) { combined = piece; first = false; }
                else { std::string joined = temp(); emit(joined + " =l call $p_concat(l " + combined + ", l " + piece + ")"); combined = joined; }
            }
            if (first) { combined = temp(); emit(combined + " =l call $p_string(l " + dataString("") + ")"); }
            emit(out + " =l copy " + combined); return out;
        }
        case ExprKind::Ident: {
            auto native = nativeIntSlots_.find(e.name);
            if (native != nativeIntSlots_.end()) {
                std::string raw = temp(); emit(raw + " =l loadl " + native->second);
                emit(out + " =l call $p_int(l " + raw + ")");
            } else emit(out + " =l call $p_env_get(l " + env + ", l " + dataString(e.name) + ")");
            return out;
        }
        case ExprKind::Paren: return expr(*e.a, env);
        case ExprKind::ArrayLit: {
            emit(out + " =l call $p_list()");
            for (const auto& a : e.args) { std::string v = expr(*a, env); emit("call $p_list_add(l " + out + ", l " + v + ")"); }
            return out;
        }
        case ExprKind::ListComp:
        case ExprKind::DictComp: return comprehension(e, env);
        case ExprKind::MapLit:
        case ExprKind::StructLit: {
            emit(out + " =l call $p_map()");
            for (size_t i = 0; i < e.args.size(); ++i) {
                std::string v = expr(*e.args[i], env);
                emit("call $p_field_set(l " + out + ", l " + dataString(e.fieldNames[i]) + ", l " + v + ")");
            }
            return out;
        }
        case ExprKind::FunctionLit: {
            auto it = functionIds_.find(e.function.get());
            if (it == functionIds_.end()) { emit(out + " =l call $p_nil()"); return out; }
            emit(out + " =l call $p_function(l $piskra_fn_" + std::to_string(it->second) + ", l " + env + ", l " + dataString(referenceFlags(*e.function)) + ", l " + std::to_string(e.function->params.size()) + ", l 1)"); return out;
        }
        case ExprKind::Field: {
            std::string obj = expr(*e.a, env);
            emit(out + " =l call $p_field(l " + obj + ", l " + dataString(e.name) + ")"); return out;
        }
        case ExprKind::Index: {
            std::string obj = expr(*e.a, env), key = expr(*e.b, env);
            emit(out + " =l call $p_index(l " + obj + ", l " + key + ")"); return out;
        }
        case ExprKind::Unary: {
            if (e.op == "await") {
                std::string task = expr(*e.a, env);
                emit(out + " =l call $p_await(l " + task + ")"); return out;
            }
            if (e.op == "spawn" || e.op == "parallel") {
                const Expr& call = *e.a;
                std::string callee;
                if (call.a) callee = expr(*call.a, env);
                else {
                    callee = temp();
                    emit(callee + " =l call $p_env_get(l " + env + ", l " + dataString(call.name) + ")");
                }
                std::vector<std::string> args;
                for (const auto& a : call.args) {
                    if (a->kind == ExprKind::Ident) {
                        std::string ref = temp(); emit(ref + " =l call $p_ref(l " + env + ", l " + dataString(a->name) + ")"); args.push_back(ref);
                    } else args.push_back(expr(*a, env));
                }
                std::string argv = argVector(args);
                emit(out + " =l call $p_spawn(l " + callee + ", l " + std::to_string(args.size()) + ", l " + argv + ", l " + (e.op == "parallel" ? "1" : "0") + ")");
                return out;
            }
            std::string a = expr(*e.a, env);
            std::string fn = (e.op == "!" || e.op == "not") ? "p_not" : e.op == "-" ? "p_neg" : "p_bit_not";
            emit(out + " =l call $" + fn + "(l " + a + ")"); return out;
        }
        case ExprKind::Binary: {
            if (isNativeIntExpr(e)) {
                std::string raw = nativeIntExpr(e);
                emit(out + " =l call $p_int(l " + raw + ")"); return out;
            }
            if (isNativeBoolExpr(e)) {
                std::string raw = nativeBoolExpr(e);
                emit(out + " =l call $p_bool(l " + raw + ")"); return out;
            }
            if (e.op == "&&" || e.op == "and" || e.op == "||" || e.op == "or") {
                std::string lhs = expr(*e.a, env), truth = temp(), slot = temp();
                std::string rhsLabel = label("logic_rhs"), shortLabel = label("logic_short"), join = label("logic_join");
                emit(truth + " =l call $p_truthy(l " + lhs + ")");
                emit(slot + " =l alloc8 8");
                bool isAnd = e.op == "&&" || e.op == "and";
                emit(std::string("jnz ") + truth + (isAnd ? ", @" + rhsLabel + ", @" + shortLabel : ", @" + shortLabel + ", @" + rhsLabel));
                emitLabel(shortLabel);
                std::string shortValue = temp();
                emit(shortValue + std::string(" =l call $p_bool(l ") + (isAnd ? "0)" : "1)"));
                emit("storel " + shortValue + ", " + slot);
                emit("jmp @" + join);
                emitLabel(rhsLabel);
                std::string rhs = expr(*e.b, env), rhsTruth = temp(), rhsValue = temp();
                emit(rhsTruth + " =l call $p_truthy(l " + rhs + ")");
                emit(rhsValue + " =l call $p_bool(l " + rhsTruth + ")");
                emit("storel " + rhsValue + ", " + slot);
                emit("jmp @" + join);
                emitLabel(join);
                emit(out + " =l loadl " + slot);
                return out;
            }
            std::string a = expr(*e.a, env), b = expr(*e.b, env), fn;
            if (e.op == "+" || e.op == "..") fn = "p_add";
            else if (e.op == "-") fn = "p_sub";
            else if (e.op == "*") fn = "p_mul";
            else if (e.op == "/") fn = "p_div";
            else if (e.op == "%") fn = "p_mod";
            else if (e.op == "&&" || e.op == "and") fn = "p_logic_and";
            else if (e.op == "||" || e.op == "or") fn = "p_logic_or";
            else if (e.op == "&") fn = "p_bit_and";
            else if (e.op == "|") fn = "p_bit_or";
            else if (e.op == "^") fn = "p_bit_xor";
            else if (e.op == "<<") fn = "p_shift_left";
            else if (e.op == ">>") fn = "p_shift_right";
            if (!fn.empty()) emit(out + " =l call $" + fn + "(l " + a + ", l " + b + ")");
            else {
                int op = e.op == "==" ? 0 : e.op == "!=" ? 1 : e.op == "<" ? 2 : e.op == "<=" ? 3 : e.op == ">" ? 4 : 5;
                emit(out + " =l call $p_cmp(l " + a + ", l " + b + ", l " + std::to_string(op) + ")");
            }
            return out;
        }
        case ExprKind::Call: {
            if (e.a && e.a->kind == ExprKind::Field) {
                const Expr& field = *e.a;
                bool extensionMethod = false;
                for (const auto& fn : program_.funcs) if (fn.extension && fn.name == field.name) { extensionMethod = true; break; }
                const bool nativeMethod = !extensionMethod && (field.name == "add" || field.name == "append" || field.name == "insert" || field.name == "remove" || field.name == "removeAt");
                std::string receiver;
                if (extensionMethod) {
                    if (field.a->kind == ExprKind::Ident) emit((receiver = temp()) + " =l call $p_ref(l " + env + ", l " + dataString(field.a->name) + ")");
                    else { std::string value = expr(*field.a, env); emit((receiver = temp()) + " =l call $p_ref_value(l " + value + ")"); }
                } else receiver = expr(*field.a, env);
                std::vector<std::string> args;
                for (const auto& a : e.args) {
                    if (!nativeMethod && a->kind == ExprKind::Ident && !nativeIntSlots_.count(a->name)) {
                        std::string ref = temp(); emit(ref + " =l call $p_ref(l " + env + ", l " + dataString(a->name) + ")"); args.push_back(ref);
                    } else args.push_back(expr(*a, env));
                }
                std::string argv = argVector(args);
                if (nativeMethod)
                    emit(out + " =l call $p_method(l " + receiver + ", l " + dataString(field.name) + ", l " + std::to_string(args.size()) + ", l " + argv + ")");
                else if (extensionMethod)
                    emit(out + " =l call $p_extension_call(l " + receiver + ", l " + dataString(field.name) + ", l " + std::to_string(args.size()) + ", l " + argv + ")");
                else {
                    std::string f = temp(); emit(f + " =l call $p_field(l " + receiver + ", l " + dataString(field.name) + ")");
                    emit(out + " =l call $p_call(l " + f + ", l " + std::to_string(args.size()) + ", l " + argv + ")");
                }
                return out;
            }
            std::string callee;
            if (e.a) callee = expr(*e.a, env);
            else {
                callee = temp();
                emit(callee + " =l call $p_env_get(l " + env + ", l " + dataString(e.name) + ")");
            }
            std::vector<std::string> args;
            for (const auto& a : e.args) {
                if (a->kind == ExprKind::Ident && !nativeIntSlots_.count(a->name)) {
                    std::string ref = temp(); emit(ref + " =l call $p_ref(l " + env + ", l " + dataString(a->name) + ")"); args.push_back(ref);
                } else args.push_back(expr(*a, env));
            }
            std::string argv = argVector(args);
            emit(out + " =l call $p_call(l " + callee + ", l " + std::to_string(args.size()) + ", l " + argv + ")");
            return out;
        }
        default:
            emit(out + " =l call $p_nil()"); return out;
    }
}

void DynamicCodegen::block(const std::vector<StmtPtr>& stmts, const std::string& env) {
    for (const auto& s : stmts) stmt(*s, env);
}
void DynamicCodegen::stmt(const Stmt& s, const std::string& env) {
    switch (s.kind) {
        case StmtKind::Destructure: {
            std::string value = expr(*s.expr, env);
            for (size_t i = 0; i < s.names.size(); ++i) {
                if (s.names[i] == "_") continue;
                std::string index = temp(), element = temp();
                emit(index + " =l call $p_int(l " + std::to_string(i + 1) + ")");
                emit(element + " =l call $p_index(l " + value + ", l " + index + ")");
                emit("call $p_env_set(l " + env + ", l " + dataString(s.names[i]) + ", l " + element + ")");
            }
            break;
        }
        case StmtKind::Assign: case StmtKind::CompoundAssign: {
            if (s.target && s.target->kind == ExprKind::Ident && nativeIntSlots_.count(s.target->name) && isNativeIntExpr(*s.expr)) {
                std::string value = nativeIntExpr(*s.expr);
                if (s.kind == StmtKind::CompoundAssign) {
                    std::string old = temp(); emit(old + " =l loadl " + nativeIntSlots_.at(s.target->name));
                    const std::string op = s.op.substr(0, s.op.size() - 1);
                    const std::string inst = op == "+" ? "add" : op == "-" ? "sub" : op == "*" ? "mul" :
                                             op == "%" ? "rem" : op == "&" ? "and" : op == "|" ? "or" :
                                             op == "^" ? "xor" : op == "<<" ? "shl" : "shr";
                    std::string combined = temp(); emit(combined + " =l " + inst + " " + old + ", " + value); value = combined;
                }
                emit("storel " + value + ", " + nativeIntSlots_.at(s.target->name));
                break;
            }
            std::string value = expr(*s.expr, env);
            if (s.kind == StmtKind::CompoundAssign) {
                std::string old;
                if (s.target->kind == ExprKind::Ident) { old = temp(); emit(old + " =l call $p_env_get(l " + env + ", l " + dataString(s.target->name) + ")"); }
                else if (s.target->kind == ExprKind::Field) { std::string obj=expr(*s.target->a,env); old=temp(); emit(old+" =l call $p_field(l "+obj+", l "+dataString(s.target->name)+")"); }
                else { std::string obj=expr(*s.target->a,env),key=expr(*s.target->b,env);old=temp();emit(old+" =l call $p_index(l "+obj+", l "+key+")"); }
                std::string op=s.op.substr(0,s.op.size()-1),fn=op=="+"?"p_add":op=="-"?"p_sub":op=="*"?"p_mul":"p_div";
                std::string combined=temp();emit(combined+" =l call $"+fn+"(l "+old+", l "+value+")");value=combined;
            }
            if(s.target->kind==ExprKind::Ident)emit("call $p_env_set(l "+env+", l "+dataString(s.target->name)+", l "+value+")");
            else if(s.target->kind==ExprKind::Field){std::string obj=expr(*s.target->a,env);emit("call $p_field_set(l "+obj+", l "+dataString(s.target->name)+", l "+value+")");}
            else {std::string obj=expr(*s.target->a,env),key=expr(*s.target->b,env);emit("call $p_index_set(l "+obj+", l "+key+", l "+value+")");}
            break;
        }
        case StmtKind::ExprStmt: (void)expr(*s.expr,env); break;
        case StmtKind::Return: {
            if(s.expr){std::string v=expr(*s.expr,env);emit("ret "+v);}
            else emit("ret 0");
            emitLabel(label("after_return"));
            break;
        }
        case StmtKind::If: {
            std::string truth;
            if (isNativeBoolExpr(*s.expr)) truth = nativeBoolExpr(*s.expr);
            else { std::string cond=expr(*s.expr,env);truth=temp();emit(truth+" =l call $p_truthy(l "+cond+")"); }
            std::string yes=label("if_yes"),no=label("if_no"),join=label("if_join");emit("jnz "+truth+", @"+yes+", @"+no);emitLabel(yes);
            std::string child=env;if(needsChildEnvironment(s.body)){child=temp();emit(child+" =l call $p_env_new(l "+env+")");}block(s.body,child);emit("jmp @"+join);emitLabel(no);
            if(!s.elseBody.empty()){std::string other=env;if(needsChildEnvironment(s.elseBody)){other=temp();emit(other+" =l call $p_env_new(l "+env+")");}block(s.elseBody,other);}
            emit("jmp @"+join);emitLabel(join);break;
        }
        case StmtKind::While: {
            std::string cond=label("while_cond"),body=label("while_body"),end=label("while_end");emit("jmp @"+cond);emitLabel(cond);
            std::string truth;
            if (isNativeBoolExpr(*s.expr)) truth=nativeBoolExpr(*s.expr);
            else { std::string value=expr(*s.expr,env);truth=temp();emit(truth+" =l call $p_truthy(l "+value+")"); }
            emit("jnz "+truth+", @"+body+", @"+end);emitLabel(body);
            std::string child=env;if(needsChildEnvironment(s.body)){child=temp();emit(child+" =l call $p_env_new(l "+env+")");}loops_.push_back({cond,end});block(s.body,child);loops_.pop_back();emit("jmp @"+cond);emitLabel(end);break;
        }
        case StmtKind::For: {
            if(s.numericFor){
                std::string lo=expr(*s.expr,env),hi=expr(*s.expr2,env),start=temp(),limit=temp();emit(start+" =l call $p_as_int(l "+lo+")");emit(limit+" =l call $p_as_int(l "+hi+")");
                std::string slot=temp();emit(slot+" =l alloc8 8");emit("storel "+start+", "+slot);std::string cond=label("nfor_cond"),body=label("nfor_body"),cont=label("nfor_cont"),end=label("nfor_end");emit("jmp @"+cond);emitLabel(cond);
                std::string i=temp(),cmp=temp();emit(i+" =l loadl "+slot);emit(cmp+" =l cslel "+i+", "+limit);emit("jnz "+cmp+", @"+body+", @"+end);emitLabel(body);
                std::string child=temp();emit(child+" =l call $p_env_new(l "+env+")");if(s.name!="_"){std::string val=temp();emit(val+" =l call $p_int(l "+i+")");emit("call $p_env_define(l "+child+", l "+dataString(s.name)+", l "+val+")");}
                loops_.push_back({cont,end});block(s.body,child);loops_.pop_back();emitLabel(cont);std::string next=temp();emit(next+" =l add "+i+", 1");emit("storel "+next+", "+slot);emit("jmp @"+cond);emitLabel(end);
            } else {
                std::string seq=expr(*s.expr2,env),slot=temp(),zero=temp();emit(slot+" =l alloc8 8");emit(zero+" =l copy 0");emit("storel "+zero+", "+slot);
                std::string cond=label("for_cond"),body=label("for_body"),cont=label("for_cont"),end=label("for_end");emit("jmp @"+cond);emitLabel(cond);std::string i=temp(),count=temp(),cmp=temp();emit(i+" =l loadl "+slot);emit(count+" =l call $p_iter_count(l "+seq+")");emit(cmp+" =l csltl "+i+", "+count);emit("jnz "+cmp+", @"+body+", @"+end);emitLabel(body);
                std::string child=temp();emit(child+" =l call $p_env_new(l "+env+")");if(s.name2.empty()){if(s.name!="_"){std::string v=temp();emit(v+" =l call $p_iter_value(l "+seq+", l "+i+")");emit("call $p_env_define(l "+child+", l "+dataString(s.name)+", l "+v+")");}}
                else{std::string k=temp(),v=temp();emit(k+" =l call $p_iter_key(l "+seq+", l "+i+")");emit(v+" =l call $p_iter_value(l "+seq+", l "+i+")");emit("call $p_env_define(l "+child+", l "+dataString(s.name)+", l "+k+")");emit("call $p_env_define(l "+child+", l "+dataString(s.name2)+", l "+v+")");}
                loops_.push_back({cont,end});block(s.body,child);loops_.pop_back();emitLabel(cont);std::string next=temp();emit(next+" =l add "+i+", 1");emit("storel "+next+", "+slot);emit("jmp @"+cond);emitLabel(end);
            }
            break;
        }
        case StmtKind::Break: if(!loops_.empty()){emit("jmp @"+loops_.back().end);emitLabel(label("after_break"));} break;
        case StmtKind::Continue: if(!loops_.empty()){emit("jmp @"+loops_.back().cont);emitLabel(label("after_continue"));} break;
        case StmtKind::Block: {std::string child=env;if(needsChildEnvironment(s.body)){child=temp();emit(child+" =l call $p_env_new(l "+env+")");}block(s.body,child);break;}
        default: break;
    }
}

std::string DynamicCodegen::emitFunction(const FuncDef& fn) {
    auto found=functionIds_.find(&fn);if(found==functionIds_.end())return "";
    discoverNativeIntLocals(fn);
    code_.clear();temp_=0;label_=0;loops_.clear();scope_=0;
    const int id=found->second;
    code_="function l $piskra_fn_"+std::to_string(id)+"(l %captured, l %argc, l %argv) {\n@start\n";
    std::string env=temp();
    if (program_.scriptMode && fn.name == "main") emit(env + " =l copy %captured");
    else emit(env+" =l call $p_env_new(l %captured)");
    for(size_t i=0;i<fn.params.size();++i){std::string value=temp();emit(value+" =l call $p_arg(l %argv, l "+std::to_string(i)+", l %argc)");emit("call $p_env_define_param(l "+env+", l "+dataString(fn.params[i].name)+", l "+value+", l "+(fn.params[i].byReference?"1":"0")+")");}
    for (const auto& name : nativeIntVars_) { std::string slot=temp();emit(slot+" =l alloc8 8");nativeIntSlots_[name]=slot; }
    if(fn.variadic){std::string rest=temp(),slot=temp();emit(rest+" =l call $p_list()");emit(slot+" =l alloc8 8");std::string start=temp();emit(start+" =l copy "+std::to_string(fn.params.size()));emit("storel "+start+", "+slot);std::string cond=label("vararg_cond"),bodyLabel=label("vararg_body"),end=label("vararg_end");emit("jmp @"+cond);emitLabel(cond);std::string i=temp(),cmp=temp();emit(i+" =l loadl "+slot);emit(cmp+" =l csltl "+i+", %argc");emit("jnz "+cmp+", @"+bodyLabel+", @"+end);emitLabel(bodyLabel);std::string value=temp();emit(value+" =l call $p_arg(l %argv, l "+i+", l %argc)");emit("call $p_list_add(l "+rest+", l "+value+")");std::string next=temp();emit(next+" =l add "+i+", 1");emit("storel "+next+", "+slot);emit("jmp @"+cond);emitLabel(end);emit("call $p_env_define(l "+env+", l "+dataString("...") + ", l "+rest+")");}
    block(fn.body,env);emitLabel("exit");emit("ret 0");code_+="}\n\n";return code_;
}

std::string DynamicCodegen::emitProgram() {
    functionIds_.clear();functions_.clear();strings_.clear();data_.clear();stringCounter_=0;collectFunctions();
    std::string body;
    for(const auto* fn:functions_)body+=emitFunction(*fn);
    code_.clear();temp_=0;
    code_="export function l $main() {\n@start\n";
    emit("call $p_init()");std::string global=temp();emit(global+" =l call $p_env_new(l 0)");emit("call $p_install_builtins(l "+global+")");
    for(const auto& fn:program_.funcs){int id=functionIds_[&fn];std::string closure=temp();emit(closure+" =l call $p_function(l $piskra_fn_"+std::to_string(id)+", l "+global+", l "+dataString(referenceFlags(fn))+", l "+std::to_string(fn.params.size())+", l 1)");if(fn.extension)emit("call $p_extension_register(l "+dataString(fn.name)+", l "+closure+")");else emit("call $p_env_define(l "+global+", l "+dataString(fn.name)+", l "+closure+")");}
    std::string mainfn=temp(),result=temp();emit(mainfn+" =l call $p_env_get(l "+global+", l "+dataString("main")+")");emit(result+" =l call $p_call(l "+mainfn+", l 0, l 0)");std::string exit=temp();emit(exit+" =l call $p_as_int(l "+result+")");emit("ret "+exit);code_+="}\n";
    return data_+"\n"+body+code_;
}
}
