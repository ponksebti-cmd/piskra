#include "dynamic_codegen.h"
#include "piskra_dynamic.h"
#include <algorithm>
#include <cstdint>
#include <climits>
#include <cstdlib>
#include <functional>
#include <sstream>

namespace piskra {
static std::string referenceFlags(const FuncDef& fn) { std::string flags; for (const auto& p : fn.params) flags.push_back(p.byReference ? '1' : '0'); return flags; }
static std::string functionSignature(const FuncDef& fn) {
    std::string out="function(";
    for (size_t i=0;i<fn.params.size();i++) { if (i) out+=", "; out+=fn.params[i].hasTypeAnn ? fn.params[i].typeAnn.str() : "Any"; }
    if (fn.variadic) { if (!fn.params.empty()) out+=", "; out+="..."; }
    out+="): "; out+=fn.hasReturnTypeAnn ? fn.returnTypeAnn.str() : "Any"; return out;
}

static bool isIntAnn(const TypeSpec& t) { return t.isNamed("Int"); }
static bool hasDefaults(const FuncDef& fn) { for (const auto& p : fn.params) if (p.defaultExpr) return true; return false; }

/* ---------- constant-integer helpers ---------- */
static bool constIntValue(const Expr& e, long long& out) {
    if (e.kind == ExprKind::IntLit) { out = e.intVal; return true; }
    if (e.kind == ExprKind::Paren) return constIntValue(*e.a, out);
    if (e.kind == ExprKind::Unary && e.op == "-" && constIntValue(*e.a, out)) {
        out = (long long)(0ULL - (unsigned long long)out);
        return true;
    }
    return false;
}

static bool stmtTreeContains(const Stmt& root, const Stmt* target) {
    if (&root == target) return true;
    for (const auto& s : root.body) if (stmtTreeContains(*s, target)) return true;
    for (const auto& s : root.elseBody) if (stmtTreeContains(*s, target)) return true;
    for (const auto& s : root.finallyBody) if (stmtTreeContains(*s, target)) return true;
    return false;
}

static bool pureNativeIntExpr(const Expr& e, const std::set<std::string>& params) {
    if (e.kind == ExprKind::IntLit) return true;
    if (e.kind == ExprKind::Ident) return params.count(e.name) != 0;
    if (e.kind == ExprKind::Paren) return pureNativeIntExpr(*e.a, params);
    if (e.kind == ExprKind::Unary)
        return (e.op == "-" || e.op == "~") && pureNativeIntExpr(*e.a, params);
    if (e.kind != ExprKind::Binary) return false;
    if (e.op != "+" && e.op != "-" && e.op != "*" && e.op != "%" && e.op != "/" &&
        e.op != "&" && e.op != "|" && e.op != "^" && e.op != "<<" && e.op != ">>") return false;
    // A literal zero divisor stays on the boxed path so it raises the usual
    // runtime error. Other constant divisors are safe natively: a proven
    // magic is used when one exists, otherwise the plain idiv sequence
    // (baseline behavior) is emitted.
    if (e.op == "%" || e.op == "/") {
        if (e.b->kind == ExprKind::IntLit && e.b->intVal == 0) return false;
    }
    return pureNativeIntExpr(*e.a, params) && pureNativeIntExpr(*e.b, params);
}

static bool integerWorkerExpr(const Expr& e, const std::set<std::string>& locals) {
    if (e.kind == ExprKind::IntLit) return true;
    if (e.kind == ExprKind::Ident) return locals.count(e.name) != 0;
    if (e.kind == ExprKind::Paren) return integerWorkerExpr(*e.a, locals);
    if (e.kind == ExprKind::Unary)
        return (e.op == "-" || e.op == "~") && integerWorkerExpr(*e.a, locals);
    if (e.kind != ExprKind::Binary) return false;
    static const std::set<std::string> ops = {"+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>"};
    if (!ops.count(e.op)) return false;
    long long divisor;
    if ((e.op == "/" || e.op == "%") && constIntValue(*e.b, divisor) && divisor == 0) return false;
    return integerWorkerExpr(*e.a, locals) && integerWorkerExpr(*e.b, locals);
}

static bool containsDynamicGlobalsInStmts(const std::vector<StmtPtr>& stmts);

// Only specialize a deliberately small, side-effect-free integer subset.
// Every parameter is checked at the call boundary; non-integer calls keep the
// ordinary dynamic implementation. Rejecting uncertain functions is the
// correctness fallback, not an error for the user.
static bool integerWorkerStmts(const std::vector<StmtPtr>& stmts, std::set<std::string>& locals,
                               const std::set<std::string>& globalNames, std::set<std::string> loopNames,
                               int loopDepth, bool& sawNumericLoop) {
    for (const auto& ptr : stmts) {
        const Stmt& s = *ptr;
        switch (s.kind) {
        case StmtKind::Assign:
            if (!s.target || s.target->kind != ExprKind::Ident || !s.expr ||
                loopNames.count(s.target->name) ||
                (globalNames.count(s.target->name) && !locals.count(s.target->name)) ||
                !integerWorkerExpr(*s.expr, locals)) return false;
            locals.insert(s.target->name);
            break;
        case StmtKind::CompoundAssign:
            if (!s.target || s.target->kind != ExprKind::Ident || !locals.count(s.target->name) ||
                loopNames.count(s.target->name) || !s.expr ||
                !integerWorkerExpr(*s.expr, locals) ||
                (s.op != "+=" && s.op != "-=" && s.op != "*=" && s.op != "/=" && s.op != "%=" &&
                 s.op != "&=" && s.op != "|=" && s.op != "^=" && s.op != "<<=" && s.op != ">>=")) return false;
            break;
        case StmtKind::For: {
            if (!s.numericFor || s.name.empty() || s.name == "_" || locals.count(s.name) ||
                !s.expr || !s.expr2 || !integerWorkerExpr(*s.expr, locals) || !integerWorkerExpr(*s.expr2, locals)) return false;
            sawNumericLoop = true;
            auto loopLocals = locals;
            auto nestedLoopNames = loopNames;
            loopLocals.insert(s.name);
            nestedLoopNames.insert(s.name);
            if (!integerWorkerStmts(s.body, loopLocals, globalNames, std::move(nestedLoopNames),
                                    loopDepth + 1, sawNumericLoop)) return false;
            if (!s.elseBody.empty()) return false;
            break;
        }
        case StmtKind::Return:
            if (s.expr && !integerWorkerExpr(*s.expr, locals)) return false;
            break;
        case StmtKind::Break:
        case StmtKind::Continue:
            if (loopDepth == 0) return false;
            break;
        case StmtKind::ExprStmt:
            if (!s.expr || !integerWorkerExpr(*s.expr, locals)) return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

static bool isIntegerSpecializable(const FuncDef& fn, const std::set<std::string>& globalNames,
                                   bool hasDynamicGlobals) {
    if (fn.params.empty() || fn.variadic || fn.extension || hasDynamicGlobals || hasDefaults(fn)) return false;
    std::set<std::string> locals;
    for (const auto& param : fn.params) {
        if (param.byReference || !locals.insert(param.name).second) return false;
    }
    bool sawLoop = false;
    return integerWorkerStmts(fn.body, locals, globalNames, {}, 0, sawLoop) && sawLoop;
}

static bool containsDynamicGlobals(const Expr& e);
static bool containsDynamicGlobalsInStmts(const std::vector<StmtPtr>& stmts) {
    for (const auto& stmt : stmts) {
        if ((stmt->expr && containsDynamicGlobals(*stmt->expr)) ||
            (stmt->expr2 && containsDynamicGlobals(*stmt->expr2)) ||
            (stmt->target && containsDynamicGlobals(*stmt->target)) ||
            containsDynamicGlobalsInStmts(stmt->body) ||
            containsDynamicGlobalsInStmts(stmt->elseBody) ||
            containsDynamicGlobalsInStmts(stmt->finallyBody)) return true;
    }
    return false;
}
static bool containsDynamicGlobals(const Expr& e) {
    if ((e.kind == ExprKind::Ident && e.name == "globals") ||
        (e.kind == ExprKind::Call && e.name == "globals")) return true;
    if (e.a && containsDynamicGlobals(*e.a)) return true;
    if (e.b && containsDynamicGlobals(*e.b)) return true;
    for (const auto& arg : e.args) if (arg && containsDynamicGlobals(*arg)) return true;
    for (const auto& part : e.strParts) if (part.expr && containsDynamicGlobals(*part.expr)) return true;
    for (const auto& clause : e.comprehension) {
        if (clause.iterable && containsDynamicGlobals(*clause.iterable)) return true;
        for (const auto& filter : clause.filters) if (filter && containsDynamicGlobals(*filter)) return true;
    }
    return e.function && containsDynamicGlobalsInStmts(e.function->body);
}
static bool containsConcurrency(const Expr& e);
static bool containsConcurrencyInStmts(const std::vector<StmtPtr>& stmts) {
    for (const auto& stmt : stmts) {
        if ((stmt->expr && containsConcurrency(*stmt->expr)) ||
            (stmt->expr2 && containsConcurrency(*stmt->expr2)) ||
            (stmt->target && containsConcurrency(*stmt->target)) ||
            containsConcurrencyInStmts(stmt->body) || containsConcurrencyInStmts(stmt->elseBody) ||
            containsConcurrencyInStmts(stmt->finallyBody)) return true;
    }
    return false;
}
static bool containsConcurrency(const Expr& e) {
    if (e.kind == ExprKind::Unary && (e.op == "spawn" || e.op == "parallel")) return true;
    if (e.a && containsConcurrency(*e.a)) return true;
    if (e.b && containsConcurrency(*e.b)) return true;
    for (const auto& arg : e.args) if (arg && containsConcurrency(*arg)) return true;
    for (const auto& part : e.strParts) if (part.expr && containsConcurrency(*part.expr)) return true;
    for (const auto& clause : e.comprehension) {
        if (clause.iterable && containsConcurrency(*clause.iterable)) return true;
        for (const auto& filter : clause.filters) if (filter && containsConcurrency(*filter)) return true;
    }
    return e.function && containsConcurrencyInStmts(e.function->body);
}

std::string DynamicCodegen::temp() { return "%t" + std::to_string(temp_++); }
std::string DynamicCodegen::label(const std::string& prefix) { return prefix + "_" + std::to_string(label_++); }
void DynamicCodegen::emit(const std::string& line) { code_ += "\t" + line + "\n"; }
void DynamicCodegen::emitLabel(const std::string& name) { code_ += "@" + name + "\n"; }

std::string DynamicCodegen::dataString(const std::string& text) {
    auto found = strings_.find(text);
    if (found != strings_.end()) return "$str_" + symPrefix_ + std::to_string(found->second);
    int id = stringCounter_++;
    strings_[text] = id;
    data_ += "data $str_" + symPrefix_ + std::to_string(id) + " = { ";
    for (unsigned char c : text) data_ += "b " + std::to_string((unsigned int)c) + ", ";
    data_ += "b 0 }\n";
    return "$str_" + symPrefix_ + std::to_string(id);
}

std::string DynamicCodegen::icDataSlot() {
    std::string name = "$ic_" + symPrefix_ + std::to_string(icCounter_++);
    data_ += "data " + name + " = { l 0, l 0, l 0, l 0, l 0 }\n";
    return name;
}

/* Inline cache for a constant-key read. The inlined fast path validates
   (map pointer, generation, non-null entry) and loads the borrowed value
   directly; a non-immortal fast-path value is registered for the current
   statement scope with p_own_cached so it outlives the statement even if its
   container is later released. The slow path calls the runtime helper, which
   returns an owned, already-registered value. */
void DynamicCodegen::emitICRead(const std::string& out, const std::string& obj, const std::string& key, bool field) {
    std::string slot = icDataSlot();
    const std::string helper = field ? "p_ic_field" : "p_ic_index";
    if (field && key == "count") { emit(out + " =l call $p_field(l " + obj + ", l " + dataString(key) + ")"); return; }
    std::string slow = label("ic_slow"), done = label("ic_done"), fast = label("ic_fast");
    std::string la = temp();
    emit(la + " =l loadl $p_locks_active");
    emit("jnz " + la + ", @" + slow + ", @" + fast);
    emitLabel(fast);
    std::string tagw = temp(), isMap = temp();
    emitTagOf(tagw, obj);
    emit(isMap + " =l ceql " + tagw + ", " + std::to_string((int)V_MAP));
    std::string k1 = label("ic_k1");
    emit("jnz " + isMap + ", @" + k1 + ", @" + slow);
    emitLabel(k1);
    std::string vaddr = temp(), venv = temp();
    emit(vaddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.map.viewEnv)));
    emit(venv + " =l loadl " + vaddr);
    std::string k2 = label("ic_k2");
    emit("jnz " + venv + ", @" + slow + ", @" + k2);
    emitLabel(k2);

    /* Shape fast path — the "illusion of dynamism": a monomorphic,
       shape-indexed load emitted inline. When the map's shape matches the
       IC's cached shape we read slots[slot]->value directly: no runtime
       call, no mutex. Anything that breaks the assumption (first touch, a
       shape transition, a missing key, a view) falls through to `slow`,
       which re-caches the shape for next time. */
    std::string icShapeAddr = temp(), icShape = temp();
    emit(icShapeAddr + " =l add " + slot + ", 24");      // ic->shape
    emit(icShape + " =l loadl " + icShapeAddr);
    std::string hasShape = temp(), cont = label("ic_cont"), noShape = label("ic_noshape");
    emit(hasShape + " =l cnel " + icShape + ", 0");
    emit("jnz " + hasShape + ", @" + cont + ", @" + noShape);
    emitLabel(cont);
    std::string objShapeAddr = temp(), objShape = temp();
    emit(objShapeAddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.map.shape)));
    emit(objShape + " =l loadl " + objShapeAddr);
    std::string shapeEq = temp(), shapeHit = label("ic_shape_hit");
    emit(shapeEq + " =l ceql " + icShape + ", " + objShape);
    emit("jnz " + shapeEq + ", @" + shapeHit + ", @" + noShape);
    emitLabel(shapeHit);
    std::string icSlotAddr = temp(), icSlot = temp();
    emit(icSlotAddr + " =l add " + slot + ", 32");       // ic->slot
    emit(icSlot + " =l loadl " + icSlotAddr);
    std::string slotsAddr = temp(), slotsPtr = temp();
    emit(slotsAddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.map.slots)));
    emit(slotsPtr + " =l loadl " + slotsAddr);           // Entry**
    std::string scaled = temp(), entryAddr = temp(), entry = temp();
    emit(scaled + " =l shl " + icSlot + ", 3");          // slot*8
    emit(entryAddr + " =l add " + slotsPtr + ", " + scaled);
    emit(entry + " =l loadl " + entryAddr);              // Entry*
    std::string entryNull = temp(), shapeOk = label("ic_shape_ok");
    emit(entryNull + " =l ceql " + entry + ", 0");
    emit("jnz " + entryNull + ", @" + slow + ", @" + shapeOk);
    emitLabel(shapeOk);
    std::string svfield = temp(), svraw = temp();
    emit(svfield + " =l add " + entry + ", " + std::to_string((long long)offsetof(Entry, value)));
    emit(svraw + " =l loadl " + svfield);
    /* tagged-SMI fast path: a true tagged integer lives in the low bit of the
       value pointer itself, so it is NOT a heap object — copy it raw, do not
       own or retain it. */
    std::string tagbits = temp(), isTagged = temp();
    emit(tagbits + " =l and " + svraw + ", 1");
    emit(isTagged + " =l cnel " + tagbits + ", 0");
    std::string sDone = label("ic_sdone"), sImm = label("ic_simm"), sTag = label("ic_stag"), rcCheck = label("ic_rccheck");
    emit("jnz " + isTagged + ", @" + sTag + ", @" + rcCheck);
    emitLabel(sTag);
    emit(out + " =l copy " + svraw);
    emit("jmp @" + done);
    emitLabel(rcCheck);
    std::string srcaddr = temp(), src = temp(), snonImm = temp();
    emit(srcaddr + " =l add " + svraw + ", " + std::to_string((long long)offsetof(PValue, rc)));
    emit(src + " =l loadl " + srcaddr);
    emit(snonImm + " =l csgel " + src + ", 0");
    emit("jnz " + snonImm + ", @" + sDone + ", @" + sImm);
    emitLabel(sDone);
    emit(out + " =l call $p_own_cached(l " + svraw + ")");
    emit("jmp @" + done);
    emitLabel(sImm);
    emit(out + " =l copy " + svraw);
    emit("jmp @" + done);

    emitLabel(noShape);
    /* Same-instance fast path (original): valid only while the very same
       map object is read again with an unchanged generation. */
    std::string icm = temp(), icmAddr = temp();
    emit(icmAddr + " =l copy " + slot);
    emit(icm + " =l loadl " + icmAddr);
    std::string neq1 = temp();
    emit(neq1 + " =l cnel " + icm + ", " + obj);
    std::string k3 = label("ic_k3");
    emit("jnz " + neq1 + ", @" + slow + ", @" + k3);
    emitLabel(k3);
    std::string genaddr = temp(), igen = temp(), icgaddr = temp(), icg = temp(), neq2 = temp();
    emit(genaddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.map.gen)));
    emit(igen + " =l loadl " + genaddr);
    emit(icgaddr + " =l add " + slot + ", 16");
    emit(icg + " =l loadl " + icgaddr);
    emit(neq2 + " =l cnel " + igen + ", " + icg);
    std::string k4 = label("ic_k4");
    emit("jnz " + neq2 + ", @" + slow + ", @" + k4);
    emitLabel(k4);
    std::string ieaddr = temp(), ientry = temp(), isz = temp();
    emit(ieaddr + " =l add " + slot + ", 8");
    emit(ientry + " =l loadl " + ieaddr);
    emit(isz + " =l ceql " + ientry + ", 0");
    std::string k5 = label("ic_k5");
    emit("jnz " + isz + ", @" + slow + ", @" + k5);
    emitLabel(k5);
    std::string vfield = temp(), vraw = temp(), rcaddr = temp(), rc = temp(), nonImm = temp();
    emit(vfield + " =l add " + ientry + ", " + std::to_string((long long)offsetof(Entry, value)));
    emit(vraw + " =l loadl " + vfield);
    /* A tagged small integer is encoded in the low bit of the value pointer
       and is NOT a heap object, so reading its rc field would fault. If the
       low bit is set the entry value is an immediate integer — jump straight
       to the immediate path that copies it raw into `out`. */
    std::string vlow = temp(), vtagged = temp(), vchk = label("ic_vchk");
    std::string doneL = label("ic_fast_done"), immL = label("ic_imm");
    emit(vlow + " =l and " + vraw + ", 1");
    emit(vtagged + " =l cnel " + vlow + ", 0");
    emit("jnz " + vtagged + ", @" + immL + ", @" + vchk);
    emitLabel(vchk);
    emit(rcaddr + " =l add " + vraw + ", " + std::to_string((long long)offsetof(PValue, rc)));
    emit(rc + " =l loadl " + rcaddr);
    emit(nonImm + " =l csgel " + rc + ", 0");
    emit(out + " =l call $p_own_cached(l " + vraw + ")");
    emit("jmp @" + done);
    emitLabel(immL);
    emit(out + " =l copy " + vraw);
    emit("jmp @" + done);
    emitLabel(slow);
    emit(out + " =l call $" + helper + "(l " + obj + ", l " + dataString(key) + ", l " + slot + ")");
    emitLabel(done);
}

void DynamicCodegen::emitInlineArith(const std::string& out, const std::string& a, const std::string& b, char op) {
    /* Smallest/maximum integer representable as a tagged SMI. Sum/difference of
       two in-range SMIs can never machine-overflow (the widest result is 2^62-2
       < 2^63), so a range check alone suffices for + and -; multiplication needs
       an explicit overflow check because the true product can exceed 2^63. */
    const long long MIN = -(1LL << 61);   // P_TAGGED_INT_MIN
    const long long MAX =  (1LL << 61) - 1; // P_TAGGED_INT_MAX
    const char *runtimeFn = op == '+' ? "p_add" : op == '-' ? "p_sub" : op == '*' ? "p_mul" :
                            op == '/' ? "p_div" : "p_mod";
    const char *inst = op == '+' ? "add" : op == '-' ? "sub" : op == '*' ? "mul" :
                      op == '/' ? "div" : "rem";

    std::string tagBoth = temp(), tagLo = temp(), isSmi = temp();
    std::string lSmi = label("iadd_smi"), lFb = label("iadd_fb"), lEnc = label("iadd_enc"), lDone = label("iadd_done");
    emit(tagBoth + " =l and " + a + ", " + b);
    emit(tagLo + " =l and " + tagBoth + ", 1");
    emit(isSmi + " =l cnel " + tagLo + ", 0");
    emit("jnz " + isSmi + ", @" + lSmi + ", @" + lFb);

    emitLabel(lSmi);
    std::string av = temp(), bv = temp(), sv = temp();
    emit(av + " =l sar " + a + ", 1");   // decode: (intptr_t)ptr >> 1
    emit(bv + " =l sar " + b + ", 1");
    if (op == '/' || op == '%') {
        /* division/modulo by zero must reach the runtime to raise the error */
        std::string isZero = temp(), lDo = label("iadd_do");
        emit(isZero + " =l ceql " + bv + ", 0");
        emit("jnz " + isZero + ", @" + lFb + ", @" + lDo);
        emitLabel(lDo);
        emit(sv + " =l " + inst + " " + av + ", " + bv);
        emit("jmp @" + lEnc);
    } else {
        emit(sv + " =l " + inst + " " + av + ", " + bv);
        std::string ovfLo = temp(), ovfHi = temp(), ovf = temp();
        emit(ovfLo + " =l csltl " + sv + ", " + std::to_string(MIN));
        emit(ovfHi + " =l csgtl " + sv + ", " + std::to_string(MAX));
        emit(ovf + " =l or " + ovfLo + ", " + ovfHi);
        if (op == '*') {
            /* catch machine overflow that a range check would miss */
            std::string x1 = temp(), x2 = temp(), xand = temp(), ovfM = temp();
            emit(x1 + " =l xor " + av + ", " + sv);
            emit(x2 + " =l xor " + bv + ", " + sv);
            emit(xand + " =l and " + x1 + ", " + x2);
            emit(ovfM + " =l csltl " + xand + ", 0");
            std::string ovf2 = temp();
            emit(ovf2 + " =l or " + ovf + ", " + ovfM);
            ovf = ovf2;
        }
        emit("jnz " + ovf + ", @" + lFb + ", @" + lEnc);
    }

    emitLabel(lEnc);
    std::string r1 = temp(), smiRes = temp();
    emit(r1 + " =l shl " + sv + ", 1");
    emit(smiRes + " =l or " + r1 + ", 1");   // re-encode: (n<<1)|1
    emit("jmp @" + lDone);

    emitLabel(lFb);
    std::string callRes = temp();
    emit(callRes + " =l call $" + runtimeFn + "(l " + a + ", l " + b + ")");
    emit("jmp @" + lDone);

    emitLabel(lDone);
    emit(out + " =l phi @" + lEnc + " " + smiRes + ", @" + lFb + " " + callRes);
}

void DynamicCodegen::emitTagOf(const std::string& out, const std::string& obj) {
    /* A true tagged small integer is encoded in the low bit of the value
       pointer and is NOT a heap object, so reading its tag word (offset 0)
       would dereference invalid memory. Test the low bit first: set => the
       value is an integer (V_INT); otherwise load the heap tag word. */
    std::string low = temp(), isTag = temp();
    std::string lImm = label("tag_imm"), lHeap = label("tag_heap"), lDone = label("tag_done");
    emit(low + " =l and " + obj + ", 1");
    emit(isTag + " =l cnel " + low + ", 0");
    emit("jnz " + isTag + ", @" + lImm + ", @" + lHeap);
    emitLabel(lImm);
    emit(out + " =l copy " + std::to_string((int)V_INT));
    emit("jmp @" + lDone);
    emitLabel(lHeap);
    emit(out + " =l loadw " + obj);
    emitLabel(lDone);
}

/* Width-aware packed-integer element load/store. `width` is a QBE temp
   holding the list's element width (1, 2, 4 or 8); anything else takes the
   8-byte path, matching the runtime's list_load_int/list_store_int. */
void DynamicCodegen::emitPackedIntLoad(const std::string& out, const std::string& items,
                                       const std::string& index, const std::string& width) {
    const std::string n1 = label("pli_n1"), n2 = label("pli_n2"), n4 = label("pli_n4");
    const std::string w1 = label("pli_w1"), w2 = label("pli_w2"), w4 = label("pli_w4"),
                      w8 = label("pli_w8"), done = label("pli_done");
    std::string c = temp();
    emit(c + " =l ceql " + width + ", 1");
    emit("jnz " + c + ", @" + w1 + ", @" + n1);
    emitLabel(n1);
    c = temp(); emit(c + " =l ceql " + width + ", 2");
    emit("jnz " + c + ", @" + w2 + ", @" + n2);
    emitLabel(n2);
    c = temp(); emit(c + " =l ceql " + width + ", 4");
    emit("jnz " + c + ", @" + w4 + ", @" + w8);
    emitLabel(w8);
    {
        std::string sh = temp(), addr = temp();
        emit(sh + " =l shl " + index + ", 3");
        emit(addr + " =l add " + items + ", " + sh);
        emit(out + " =l loadl " + addr);
        emit("jmp @" + done);
    }
    emitLabel(w1);
    {
        std::string addr = temp();
        emit(addr + " =l add " + items + ", " + index);
        emit(out + " =l loadsb " + addr);
        emit("jmp @" + done);
    }
    emitLabel(w2);
    {
        std::string sh = temp(), addr = temp();
        emit(sh + " =l shl " + index + ", 1");
        emit(addr + " =l add " + items + ", " + sh);
        emit(out + " =l loadsh " + addr);
        emit("jmp @" + done);
    }
    emitLabel(w4);
    {
        std::string sh = temp(), addr = temp();
        emit(sh + " =l shl " + index + ", 2");
        emit(addr + " =l add " + items + ", " + sh);
        emit(out + " =l loadsw " + addr);
    }
    emitLabel(done);
}

void DynamicCodegen::emitPackedIntStore(const std::string& items, const std::string& index,
                                        const std::string& value0, const std::string& width) {
    /* Round-trip through an opaque add/subtract of the runtime width so a
       literal-propagated constant is never emitted as an immediate operand
       of a narrow store (the assembler warns about shortening it, even
       though the width-fit guard makes the truncation exact). */
    std::string value = temp();
    {
        std::string t1 = temp(), v = temp();
        emit(t1 + " =l add " + value0 + ", " + width);
        emit(v + " =l sub " + t1 + ", " + width);
        value = v;
    }
    const std::string n1 = label("psi_n1"), n2 = label("psi_n2"), n4 = label("psi_n4");
    const std::string w1 = label("psi_w1"), w2 = label("psi_w2"), w4 = label("psi_w4"),
                      w8 = label("psi_w8"), done = label("psi_done");
    std::string c = temp();
    emit(c + " =l ceql " + width + ", 1");
    emit("jnz " + c + ", @" + w1 + ", @" + n1);
    emitLabel(n1);
    c = temp(); emit(c + " =l ceql " + width + ", 2");
    emit("jnz " + c + ", @" + w2 + ", @" + n2);
    emitLabel(n2);
    c = temp(); emit(c + " =l ceql " + width + ", 4");
    emit("jnz " + c + ", @" + w4 + ", @" + w8);
    emitLabel(w8);
    {
        std::string sh = temp(), addr = temp();
        emit(sh + " =l shl " + index + ", 3");
        emit(addr + " =l add " + items + ", " + sh);
        emit("storel " + value + ", " + addr);
        emit("jmp @" + done);
    }
    emitLabel(w1);
    {
        std::string addr = temp();
        emit(addr + " =l add " + items + ", " + index);
        emit("storeb " + value + ", " + addr);
        emit("jmp @" + done);
    }
    emitLabel(w2);
    {
        std::string sh = temp(), addr = temp();
        emit(sh + " =l shl " + index + ", 1");
        emit(addr + " =l add " + items + ", " + sh);
        emit("storeh " + value + ", " + addr);
        emit("jmp @" + done);
    }
    emitLabel(w4);
    {
        std::string sh = temp(), addr = temp();
        emit(sh + " =l shl " + index + ", 2");
        emit(addr + " =l add " + items + ", " + sh);
        emit("storew " + value + ", " + addr);
    }
    emitLabel(done);
}

/* Jump to successLabel when `value` fits the packed element `width`, else
   to failLabel. Width 0 (a still-empty integer list) and any other width
   fail, so the runtime fallback establishes/widens the storage. */
void DynamicCodegen::emitIntWidthFitGuard(const std::string& value, const std::string& width,
                                          const std::string& successLabel, const std::string& failLabel) {
    /* Arithmetic fit test: sign-extending the low `width` bytes must
       reproduce the whole value. Width 0 (still-empty list) fails so the
       runtime fallback establishes storage. */
    std::string zero = temp(), bits = temp(), shift = temp(), lo = temp(), sign = temp(), eq = temp();
    const std::string ok = label("fit_ok");
    emit(zero + " =l ceql " + width + ", 0");
    emit("jnz " + zero + ", @" + failLabel + ", @" + ok);
    emitLabel(ok);
    emit(bits + " =l mul " + width + ", 8");
    emit(shift + " =l sub 64, " + bits);
    emit(lo + " =l shl " + value + ", " + shift);
    emit(sign + " =l sar " + lo + ", " + shift);
    emit(eq + " =l ceql " + sign + ", " + value);
    emit("jnz " + eq + ", @" + successLabel + ", @" + failLabel);
}

/* Guarded inline `list[rawIndex]` for a proven-integer 1-based index: when
   the container is a non-null integer-only list and rawIndex is in bounds,
   load the packed element directly and box it; otherwise fall back to
   p_index_int (generic lists, maps, strings, refs, out-of-range). Callers
   only emit this sequence when the program has no concurrency, so the
   unlocked reads cannot race a mutation. */
void DynamicCodegen::emitGuardedIntListIndex(const std::string& out, const std::string& obj,
                                             const std::string& rawIndex) {
    const std::string slow = label("li_slow"), done = label("li_done"), fast = label("li_fast");
    const std::string c2 = label("li_c2"), c3 = label("li_c3"), c4 = label("li_c4");
    std::string t = temp(), storage = temp();
    emit(t + " =l ceql " + obj + ", 0");
    emit("jnz " + t + ", @" + slow + ", @" + c2);
    emitLabel(c2);
    {
        std::string tagw = temp(), isList = temp();
        emitTagOf(tagw, obj);
        emit(isList + " =l ceql " + tagw + ", " + std::to_string((int)V_LIST));
        emit("jnz " + isList + ", @" + c3 + ", @" + slow);
    }
    emitLabel(c3);
    {
        std::string addr = temp(), isInt = temp(), isBool = temp(), hasIo = temp();
        emit(addr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.storageKind)));
        emit(storage + " =l loadw " + addr);
        emit(isInt + " =l ceql " + storage + ", " + std::to_string((int)P_LIST_INT));
        emit(isBool + " =l ceql " + storage + ", " + std::to_string((int)P_LIST_BOOL));
        emit(hasIo + " =l or " + isInt + ", " + isBool);
        emit("jnz " + hasIo + ", @" + c4 + ", @" + slow);
    }
    emitLabel(c4);
    std::string len = temp(), idx0 = temp();
    {
        std::string addr = temp(), inb = temp(), nonneg = temp(), ok = temp();
        emit(addr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.len)));
        emit(len + " =l loadl " + addr);
        emit(idx0 + " =l sub " + rawIndex + ", 1");
        emit(nonneg + " =l cslel 0, " + idx0);
        emit(inb + " =l csltl " + idx0 + ", " + len);
        emit(ok + " =l and " + nonneg + ", " + inb);
        emit("jnz " + ok + ", @" + fast + ", @" + slow);
    }
    emitLabel(fast);
    {
        std::string iaddr = temp(), items = temp(), waddr = temp(), width = temp(), raw = temp(), boxed = temp();
        emit(iaddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.intItems)));
        emit(items + " =l loadl " + iaddr);
        emit(waddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.width)));
        emit(width + " =l loadw " + waddr);
        emitPackedIntLoad(raw, items, idx0, width);
        std::string boolKind = temp(), asBool = label("li_bool"), asInt = label("li_int"), boxedDone = label("li_boxed");
        emit(boolKind + " =l ceql " + storage + ", " + std::to_string((int)P_LIST_BOOL));
        emit("jnz " + boolKind + ", @" + asBool + ", @" + asInt);
        emitLabel(asBool);
        emit(boxed + " =l call $p_bool(l " + raw + ")");
        emit("jmp @" + boxedDone);
        emitLabel(asInt);
        emit(boxed + " =l call $p_int(l " + raw + ")");
        emit("jmp @" + boxedDone);
        emitLabel(boxedDone);
        emit(out + " =l copy " + boxed);
        emit("jmp @" + done);
    }
    emitLabel(slow);
    emit(out + " =l call $p_index_int(l " + obj + ", l " + rawIndex + ")");
    emitLabel(done);
}

/* Guarded inline push of a proven integer onto an integer-only list with
   spare capacity and a fitting element width; every other case (generic
   list, full buffer, width establishment/widening, locks active) falls
   back to p_list_push_int. Callers only emit this when the program has
   no concurrency. */
void DynamicCodegen::emitGuardedIntListPush(const std::string& out, const std::string& list,
                                            const std::string& value) {
    const std::string slow = label("lp_slow"), done = label("lp_done"), fast = label("lp_fast");
    const std::string c2 = label("lp_c2"), c3 = label("lp_c3"), c4 = label("lp_c4"), c2f = label("lp_c2f");
    std::string t = temp();
    emit(t + " =l ceql " + list + ", 0");
    emit("jnz " + t + ", @" + slow + ", @" + c2);
    emitLabel(c2);
    {
        std::string tagw = temp(), isList = temp();
        emitTagOf(tagw, list);
        emit(isList + " =l ceql " + tagw + ", " + std::to_string((int)V_LIST));
        emit("jnz " + isList + ", @" + c2f + ", @" + slow);
    }
    /* A frozen (const) list must never take the inline store: the slow
       path's runtime call raises the const-mutation error. */
    emitLabel(c2f);
    {
        std::string faddr = temp(), frz = temp();
        emit(faddr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, frozen)));
        emit(frz + " =l loadw " + faddr);
        emit("jnz " + frz + ", @" + slow + ", @" + c3);
    }
    emitLabel(c3);
    {
        std::string addr = temp(), io = temp(), hasIo = temp();
        emit(addr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, as.list.storageKind)));
        emit(io + " =l loadw " + addr);
        emit(hasIo + " =l ceql " + io + ", 1");
        emit("jnz " + hasIo + ", @" + c4 + ", @" + slow);
    }
    emitLabel(c4);
    std::string len = temp(), width = temp();
    {
        std::string laddr = temp(), caddr = temp(), cap = temp(), hasRoom = temp();
        emit(laddr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, as.list.len)));
        emit(len + " =l loadl " + laddr);
        emit(caddr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, as.list.cap)));
        emit(cap + " =l loadl " + caddr);
        emit(hasRoom + " =l csltl " + len + ", " + cap);
        std::string waddr = temp();
        emit(waddr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, as.list.width)));
        emit(width + " =l loadw " + waddr);
        emit("jnz " + hasRoom + ", @" + c4 + "_fit, @" + slow);
    }
    const std::string fitEntry = c4 + "_fit";
    emitLabel(fitEntry);
    emitIntWidthFitGuard(value, width, fast, slow);
    emitLabel(fast);
    {
        std::string iaddr = temp(), items = temp();
        emit(iaddr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, as.list.intItems)));
        emit(items + " =l loadl " + iaddr);
        emitPackedIntStore(items, len, value, width);
        std::string laddr = temp(), next = temp();
        emit(laddr + " =l add " + list + ", " + std::to_string((long long)offsetof(PValue, as.list.len)));
        emit(next + " =l add " + len + ", 1");
        emit("storel " + next + ", " + laddr);
        emit(out + " =l call $p_nil()");
        emit("jmp @" + done);
    }
    emitLabel(slow);
    emit(out + " =l call $p_list_push_int(l " + list + ", l " + value + ")");
    emitLabel(done);
}

/* Guarded inline `list[rawIndex] = rawValue`: only a matching packed
   integer/bool list may take the fast path. Fallbacks preserve the value's
   type, including append, widening, promotion and errors. */
void DynamicCodegen::emitGuardedIntListIndexSet(const std::string& obj, const std::string& rawIndex,
                                                const std::string& rawValue, bool boolean) {
    const std::string slow = label("ls_slow"), done = label("ls_done"), fast = label("ls_fast");
    const std::string c2 = label("ls_c2"), c3 = label("ls_c3"), c4 = label("ls_c4"), c2f = label("ls_c2f");
    std::string t = temp();
    emit(t + " =l ceql " + obj + ", 0");
    emit("jnz " + t + ", @" + slow + ", @" + c2);
    emitLabel(c2);
    {
        std::string tagw = temp(), isList = temp();
        emitTagOf(tagw, obj);
        emit(isList + " =l ceql " + tagw + ", " + std::to_string((int)V_LIST));
        emit("jnz " + isList + ", @" + c2f + ", @" + slow);
    }
    /* Frozen (const) containers fall back to the runtime, which raises. */
    emitLabel(c2f);
    {
        std::string faddr = temp(), frz = temp();
        emit(faddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, frozen)));
        emit(frz + " =l loadw " + faddr);
        emit("jnz " + frz + ", @" + slow + ", @" + c3);
    }
    emitLabel(c3);
    {
        std::string addr = temp(), io = temp(), matching = temp();
        emit(addr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.storageKind)));
        emit(io + " =l loadw " + addr);
        emit(matching + " =l ceql " + io + ", " + std::to_string((int)(boolean ? P_LIST_BOOL : P_LIST_INT)));
        emit("jnz " + matching + ", @" + c4 + ", @" + slow);
    }
    emitLabel(c4);
    std::string idx0 = temp(), width = temp();
    {
        std::string laddr = temp(), len = temp(), nonneg = temp(), inb = temp(), ok = temp();
        emit(laddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.len)));
        emit(len + " =l loadl " + laddr);
        emit(idx0 + " =l sub " + rawIndex + ", 1");
        emit(nonneg + " =l cslel 0, " + idx0);
        emit(inb + " =l csltl " + idx0 + ", " + len);
        emit(ok + " =l and " + nonneg + ", " + inb);
        std::string waddr = temp();
        emit(waddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.width)));
        emit(width + " =l loadw " + waddr);
        emit("jnz " + ok + ", @" + c4 + "_fit, @" + slow);
    }
    const std::string fitEntry = c4 + "_fit";
    emitLabel(fitEntry);
    emitIntWidthFitGuard(rawValue, width, fast, slow);
    emitLabel(fast);
    {
        std::string iaddr = temp(), items = temp();
        emit(iaddr + " =l add " + obj + ", " + std::to_string((long long)offsetof(PValue, as.list.intItems)));
        emit(items + " =l loadl " + iaddr);
        emitPackedIntStore(items, idx0, rawValue, width);
        emit("jmp @" + done);
    }
    emitLabel(slow);
    emit(std::string("call $") + (boolean ? "p_index_set_bool" : "p_index_set_int") + "(l " + obj + ", l " + rawIndex + ", l " + rawValue + ")");
    emitLabel(done);
}

/* Truncating division / remainder of a raw int64 by a nonzero int64
   constant. Returns the quotient (wantRem=false) or the remainder (true). */
std::string DynamicCodegen::emitConstDivMod(const std::string& x, long long d, bool wantRem) {
    /* The IL carries the plain operation; QBE's instruction selection
       strength-reduces constant divisors (magic multiply or shift), so no
       division instruction survives for constants that have a magic. */
    std::string value = temp();
    emit(value + " =l " + std::string(wantRem ? "rem " : "div ") + x + ", " + std::to_string(d));
    return value;
}

void DynamicCodegen::emitDivZeroGuard(const std::string& divisor, bool isMod) {
    std::string isz = temp(), zero = label(isMod ? "mod_zero" : "div_zero"), cont = label(isMod ? "mod_cont" : "div_cont");
    emit(isz + " =l ceql " + divisor + ", 0");
    emit("jnz " + isz + ", @" + zero + ", @" + cont);
    emitLabel(zero);
    emit(std::string("call $") + (isMod ? "p_mod_zero" : "p_div_zero") + "()");
    emit("jmp @" + cont);
    emitLabel(cont);
}

std::string DynamicCodegen::emitGuardedConstDivMod(const std::string& left, long long d, bool isMod) {
    /* Sign-guarded division: for a non-negative dividend the unsigned opcode
       gives the identical result, and QBE's isel then skips the absolute value
       plus the sign fix-up (roughly five instructions) on the hot path.
       Negative dividends take the signed branch, so semantics are unchanged
       for every input. */
    std::string res = temp(), cond = temp();
    std::string signedL = label("div_sg"), unsL = label("div_uns"), doneL = label("div_done");
    emit(cond + " =l csgel " + left + ", 0");
    emit("jnz " + cond + ", @" + unsL + ", @" + signedL);
    emitLabel(signedL);
    emit(res + " =l " + std::string(isMod ? "rem " : "div ") + left + ", " + std::to_string(d));
    emit("jmp @" + doneL);
    emitLabel(unsL);
    emit(res + " =l " + std::string(isMod ? "urem " : "udiv ") + left + ", " + std::to_string(d));
    emitLabel(doneL);
    return res;
}

void DynamicCodegen::collectExpr(const Expr& e, const FuncDef* owner) {
    if (e.kind == ExprKind::FunctionLit && e.function && !functionIds_.count(e.function.get())) {
        int id = static_cast<int>(functions_.size());
        functionIds_[e.function.get()] = id;
        functions_.push_back(e.function.get());
        for (const auto& param : e.function->params) if (param.defaultExpr) collectExpr(*param.defaultExpr, e.function.get());
        collectStmts(e.function->body, e.function.get());
    }
    if (e.a) collectExpr(*e.a, owner);
    if (e.b) collectExpr(*e.b, owner);
    for (const auto& a : e.args) if (a) collectExpr(*a, owner);
    for (const auto& clause : e.comprehension) {
        if (clause.iterable) collectExpr(*clause.iterable, owner);
        for (const auto& filter : clause.filters) if (filter) collectExpr(*filter, owner);
    }
    for (const auto& p : e.strParts) if (p.expr) collectExpr(*p.expr, owner);
}
void DynamicCodegen::collectStmts(const std::vector<StmtPtr>& stmts, const FuncDef* owner) {
    for (const auto& s : stmts) {
        if (s->expr) collectExpr(*s->expr, owner);
        if (s->expr2) collectExpr(*s->expr2, owner);
        if (s->target) collectExpr(*s->target, owner);
        if (s->kind == StmtKind::Try && !tryArms_.count(s.get())) {
            /* Compile each arm as an ordinary function closing over the
               enclosing environment. Bodies are moved out of the Try
               statement into the arm FuncDefs (the Try statement is never
               revisited for emission of its bodies). */
            auto makeArm = [&](std::vector<StmtPtr>& body, const std::string& paramName, bool hasParam) {
                auto fn = std::make_shared<FuncDef>();
                fn->name = "__try_arm";
                fn->tryArm = true;
                if (owner && owner->hasReturnTypeAnn) { fn->hasReturnTypeAnn = true; fn->returnTypeAnn = owner->returnTypeAnn; }
                fn->pos = s->pos;
                if (hasParam) { Param p; p.name = paramName; p.pos = s->pos; fn->params.push_back(p); }
                fn->body = std::move(body);
                body.clear();
                int id = static_cast<int>(functions_.size());
                armStorage_.push_back(fn);
                functionIds_[fn.get()] = id;
                functions_.push_back(fn.get());
                return id;
            };
            TryArms arms;
            arms.tryId = makeArm(s->body, "", false);
            arms.catchId = s->hasCatch ? makeArm(s->elseBody, s->catchName.empty() ? "__error" : s->catchName, true) : -1;
            arms.finallyId = s->hasFinally ? makeArm(s->finallyBody, "", false) : -1;
            tryArms_[s.get()] = arms;
            for (const auto& id : {arms.tryId, arms.catchId, arms.finallyId}) {
                if (id < 0) continue;
                collectStmts(functions_[static_cast<size_t>(id)]->body, owner);
            }
            /* Nested statements inside the arms need their closures registered
               too (nested try/catch and function literals). The arm FuncDefs
               are appended to functions_ and collected in the emitProgram
               loop as they are visited. */
        }
        collectStmts(s->body, owner);
        collectStmts(s->elseBody, owner);
        collectStmts(s->finallyBody, owner);
    }
}
void DynamicCodegen::collectFunctions() {
    for (const auto& fn : program_.funcs) {
        int id = static_cast<int>(functions_.size());
        functionIds_[&fn] = id;
        functions_.push_back(&fn);
    }
    for (const auto& fn : program_.funcs) { for (const auto& param : fn.params) if (param.defaultExpr) collectExpr(*param.defaultExpr, &fn); collectStmts(fn.body, &fn); }
}

void DynamicCodegen::prepareInlineIntFunctions() {
    inlineIntFunctions_.clear();
    stableBuiltins_.clear();
    allowUnlockedMapReads_ = true;
    std::set<std::string> functionNames, unsafeNames, assignedNames, boundNames;
    std::map<std::string, size_t> definitionCounts;
    for (const auto& fn : program_.funcs) {
        functionNames.insert(fn.name);
        boundNames.insert(fn.name);
        for (const auto& param : fn.params) boundNames.insert(param.name);
        ++definitionCounts[fn.name];
    }
    bool observesGlobals = false;
    std::function<void(const Expr&)> collectExprBindings = [&](const Expr& e) {
        if (e.a) collectExprBindings(*e.a);
        if (e.b) collectExprBindings(*e.b);
        for (const auto& arg : e.args) if (arg) collectExprBindings(*arg);
        for (const auto& part : e.strParts) if (part.expr) collectExprBindings(*part.expr);
        for (const auto& clause : e.comprehension) {
            for (const auto& t : clause.targets) boundNames.insert(t);
            if (clause.iterable) collectExprBindings(*clause.iterable);
            for (const auto& f : clause.filters) if (f) collectExprBindings(*f);
        }
    };
    std::function<void(const std::vector<StmtPtr>&)> inspect = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) {
            if (stmt->target && stmt->target->kind == ExprKind::Ident) {
                assignedNames.insert(stmt->target->name);
                boundNames.insert(stmt->target->name);
                if (functionNames.count(stmt->target->name)) unsafeNames.insert(stmt->target->name);
            }
            if (stmt->kind == StmtKind::For) {
                if (!stmt->name.empty()) boundNames.insert(stmt->name);
                if (!stmt->name2.empty()) boundNames.insert(stmt->name2);
            }
            for (const auto& n : stmt->names) boundNames.insert(n);
            if (stmt->kind == StmtKind::Import && !stmt->reexport) {
                if (!stmt->modLocal.empty()) boundNames.insert(stmt->modLocal);
                for (const auto& pr : stmt->modNames) boundNames.insert(pr.second);
            }
            for (const Expr* e : {stmt->expr.get(), stmt->expr2.get(), stmt->target.get()}) {
                if (e && containsDynamicGlobals(*e)) observesGlobals = true;
                if (e && containsConcurrency(*e)) allowUnlockedMapReads_ = false;
                if (e) collectExprBindings(*e);
            }
            inspect(stmt->body);
            inspect(stmt->elseBody);
            inspect(stmt->finallyBody);
        }
    };
    for (const auto& fn : program_.funcs) inspect(fn.body);
    /* An intrinsic may only replace a builtin call when no binding anywhere in
       the program can shadow that name (assignment, parameter, loop variable,
       function name, or a globals() view write). */
    for (const char* name : {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"})
        if (!observesGlobals && !boundNames.count(name)) stableBuiltins_.insert(name);
    if (observesGlobals) return;

    for (const auto& fn : program_.funcs) {
        if (fn.extension || fn.variadic || fn.isAsync || fn.isThread || hasDefaults(fn) || definitionCounts[fn.name] != 1 || unsafeNames.count(fn.name) ||
            fn.body.size() != 1 || fn.body.front()->kind != StmtKind::Return || !fn.body.front()->expr) continue;
        std::set<std::string> params;
        bool safe = true;
        for (const auto& param : fn.params) {
            if (param.byReference || !params.insert(param.name).second || (param.hasTypeAnn && !isIntAnn(param.typeAnn))) safe = false;
        }
        if (fn.hasReturnTypeAnn && !isIntAnn(fn.returnTypeAnn)) safe = false;
        if (safe && pureNativeIntExpr(*fn.body.front()->expr, params)) inlineIntFunctions_[fn.name] = &fn;
    }
}

bool DynamicCodegen::canInlineIntCall(const Expr& e) const {
    if (e.kind != ExprKind::Call || e.a || e.name.empty()) return false;
    auto found = inlineIntFunctions_.find(e.name);
    if (found == inlineIntFunctions_.end() || inlineIntShadowedNames_.count(e.name) ||
        found->second->isAsync || found->second->isThread ||
        e.args.size() != found->second->params.size()) return false;
    for (const auto& arg : e.args) if (!isNativeIntExpr(*arg)) return false;
    return true;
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
    long long folded = 0;
    if (constIntExprValue(e, folded)) return true;
    if (e.kind == ExprKind::Index && e.a && e.a->kind == ExprKind::Ident && e.b && e.b->kind == ExprKind::IntLit) {
        auto elems = literalListIntValues_.find(e.a->name);
        if (elems != literalListIntValues_.end() && e.b->intVal >= 1 && e.b->intVal <= (long long)elems->second.size()) return true;
    }
    if (e.kind == ExprKind::Field && e.a && e.a->kind == ExprKind::Ident) {
        auto fields = literalMapIntFields_.find(e.a->name);
        if (fields != literalMapIntFields_.end() && fields->second.count(e.name)) return true;
    }
    if (e.kind == ExprKind::Call && !e.a && e.name == "len" && stableBuiltins_.count("len") &&
        !inlineIntShadowedNames_.count("len") && e.args.size() == 1 && e.args[0]->kind == ExprKind::Ident) {
        return literalLengths_.count(e.args[0]->name) > 0;
    }
    if (e.kind == ExprKind::IntLit) return true;
    if (e.kind == ExprKind::Ident) return nativeIntBindings_.count(e.name) || nativeIntVars_.count(e.name);
    if (e.kind == ExprKind::Index && e.a && e.a->kind == ExprKind::Ident && e.b && e.b->kind == ExprKind::StringLit) {
        std::string key;
        for (const auto& part : e.b->strParts) { if (part.expr) return false; key += part.text; }
        auto map = staticMapIntFields_.find(e.a->name);
        return map != staticMapIntFields_.end() && map->second.count(key);
    }
    if (e.kind == ExprKind::Call) return canInlineIntCall(e);
    if (e.kind == ExprKind::Paren) return isNativeIntExpr(*e.a);
    if (e.kind == ExprKind::Unary) return (e.op == "-" || e.op == "~") && isNativeIntExpr(*e.a);
    if (e.kind != ExprKind::Binary) return false;
    if (e.op != "+" && e.op != "-" && e.op != "*" && e.op != "%" && e.op != "/" &&
        e.op != "&" && e.op != "|" && e.op != "^" && e.op != "<<" && e.op != ">>") return false;
    if (e.op == "%" || e.op == "/") {
        long long c;
        /* A constant zero divisor stays on the boxed path so it raises the
           usual runtime error. Any other divisor (constant or runtime) runs
           natively with a zero guard; constants additionally get a magic
           reduction when one exists. */
        if (constIntValue(*e.b, c) && c == 0) return false;
    }
    return isNativeIntExpr(*e.a) && isNativeIntExpr(*e.b);
}

bool DynamicCodegen::isNativeBoolExpr(const Expr& e) const {
    if (e.kind == ExprKind::Index && e.a && e.b && isNativeIntExpr(*e.b)) return true;
    if (e.kind != ExprKind::Binary || (e.op != "==" && e.op != "!=" && e.op != "<" &&
        e.op != "<=" && e.op != ">" && e.op != ">=")) return false;
    return isNativeIntExpr(*e.a) && isNativeIntExpr(*e.b);
}

std::string DynamicCodegen::nativeIntExpr(const Expr& e) {
    if (e.kind == ExprKind::Call && canInlineIntCall(e)) {
        const FuncDef& fn = *inlineIntFunctions_.at(e.name);
        std::vector<std::string> values;
        values.reserve(e.args.size());
        for (const auto& arg : e.args) values.push_back(nativeIntExpr(*arg));
        auto savedBindings = nativeIntBindings_;
        for (size_t i = 0; i < values.size(); ++i) nativeIntBindings_[fn.params[i].name] = values[i];
        std::string result = nativeIntExpr(*fn.body.front()->expr);
        nativeIntBindings_ = std::move(savedBindings);
        return result;
    }
    if (e.kind == ExprKind::Paren) return nativeIntExpr(*e.a);
    long long folded = 0;
    if (constIntExprValue(e, folded)) {
        std::string value = temp(); emit(value + " =l copy " + std::to_string(folded)); return value;
    }
    if (e.kind == ExprKind::Index && e.a && e.a->kind == ExprKind::Ident && e.b && e.b->kind == ExprKind::IntLit) {
        std::string value = temp();
        emit(value + " =l copy " + std::to_string(literalListIntValues_.at(e.a->name)[(size_t)e.b->intVal - 1]));
        return value;
    }
    if (e.kind == ExprKind::Field && e.a && e.a->kind == ExprKind::Ident) {
        std::string value = temp();
        emit(value + " =l copy " + std::to_string(literalMapIntFields_.at(e.a->name).at(e.name)));
        return value;
    }
    if (e.kind == ExprKind::Call && !e.a && e.name == "len" && stableBuiltins_.count("len") &&
        !inlineIntShadowedNames_.count("len") && e.args.size() == 1 && e.args[0]->kind == ExprKind::Ident) {
        std::string value = temp();
        emit(value + " =l copy " + std::to_string(literalLengths_.at(e.args[0]->name)));
        return value;
    }
    if (e.kind == ExprKind::IntLit) {
        std::string value = temp(); emit(value + " =l copy " + std::to_string(e.intVal)); return value;
    }
    if (e.kind == ExprKind::Ident) {
        auto binding = nativeIntBindings_.find(e.name);
        if (binding != nativeIntBindings_.end()) return binding->second;
        std::string value = temp(); emit(value + " =l loadl " + nativeIntSlots_.at(e.name)); return value;
    }
    if (e.kind == ExprKind::Index && e.a && e.a->kind == ExprKind::Ident && e.b && e.b->kind == ExprKind::StringLit) {
        std::string key;
        for (const auto& part : e.b->strParts) if (!part.expr) key += part.text;
        long long number = staticMapIntFields_.at(e.a->name).at(key);
        std::string value = temp(); emit(value + " =l copy " + std::to_string(number)); return value;
    }
    if (e.kind == ExprKind::Unary) {
        std::string operand = nativeIntExpr(*e.a), value = temp();
        if (e.op == "-") emit(value + " =l sub 0, " + operand);
        else emit(value + " =l xor " + operand + ", -1");
        return value;
    }
    std::string left = nativeIntExpr(*e.a), right = nativeIntExpr(*e.b), value = temp();
    if (e.op == "/" || e.op == "%") {
        long long d = 0;
        if (constIntValue(*e.b, d) && d != 0) {
            if (d > 0) return emitGuardedConstDivMod(left, d, e.op == "%");
            return emitConstDivMod(left, d, e.op == "%");
        }
        emitDivZeroGuard(right, e.op == "%");
        emit(value + " =l " + std::string(e.op == "%" ? "rem " : "div ") + left + ", " + right);
        return value;
    }
    const std::string op = e.op == "+" ? "add" : e.op == "-" ? "sub" : e.op == "*" ? "mul" :
                           e.op == "&" ? "and" : e.op == "|" ? "or" :
                           e.op == "^" ? "xor" : e.op == "<<" ? "shl" : "sar";
    emit(value + " =l " + op + " " + left + ", " + right);
    return value;
}

bool DynamicCodegen::loopBindingSafe(const Stmt& loop) const {
    if (loop.name.empty() || loop.name == "_" || !loop.name2.empty() || hasConcurrency_) return false;
    for (const auto& fn : program_.funcs)
        if (containsDynamicGlobalsInStmts(fn.body)) return false;
    std::function<bool(const Expr&)> unsafeExpr = [&](const Expr& e) {
        if (e.kind == ExprKind::FunctionLit) return true;
        if (e.a && unsafeExpr(*e.a)) return true;
        if (e.b && unsafeExpr(*e.b)) return true;
        for (const auto& a : e.args) if (a && unsafeExpr(*a)) return true;
        for (const auto& p : e.strParts) if (p.expr && unsafeExpr(*p.expr)) return true;
        for (const auto& c : e.comprehension) {
            for (const auto& target : c.targets) if (target == loop.name) return true;
            if (c.iterable && unsafeExpr(*c.iterable)) return true;
            for (const auto& f : c.filters) if (f && unsafeExpr(*f)) return true;
        }
        return false;
    };
    std::function<bool(const std::vector<StmtPtr>&)> unsafeStmts = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& st : stmts) {
            if (st->kind == StmtKind::Try) return true;
            if ((st->kind == StmtKind::Assign || st->kind == StmtKind::CompoundAssign) && st->target &&
                st->target->kind == ExprKind::Ident && st->target->name == loop.name) return true;
            if (st->kind == StmtKind::For && (st->name == loop.name || st->name2 == loop.name)) return true;
            if (st->kind == StmtKind::Destructure)
                for (const auto& target : st->names) if (target == loop.name) return true;
            if ((st->expr && unsafeExpr(*st->expr)) || (st->expr2 && unsafeExpr(*st->expr2)) ||
                (st->target && unsafeExpr(*st->target)) || unsafeStmts(st->body) ||
                unsafeStmts(st->elseBody) || unsafeStmts(st->finallyBody)) return true;
        }
        return false;
    };
    return !unsafeStmts(loop.body) && !unsafeStmts(loop.elseBody) && !unsafeStmts(loop.finallyBody);
}

bool DynamicCodegen::rangeForBounds(const Stmt& s, const Expr*& lo, const Expr*& hi) const {
    lo = nullptr; hi = nullptr;
    if (s.numericFor || !s.name2.empty() || s.name == "_" || !s.expr2) return false;
    if (s.expr2->kind != ExprKind::Call || s.expr2->name != "range") return false;
    if (!stableBuiltins_.count("range")) return false;
    const auto& a = s.expr2->args;
    if (a.size() == 1) { hi = a[0].get(); return true; }
    if (a.size() == 2) { lo = a[0].get(); hi = a[1].get(); return true; }
    if (a.size() == 3 && a[2] && a[2]->kind == ExprKind::IntLit && a[2]->intVal == 1) {
        lo = a[0].get(); hi = a[1].get(); return true;
    }
    return false; /* step != 1 (or non-literal): keep the generic iterable path */
}

std::string DynamicCodegen::nativeBoolExpr(const Expr& e, const std::string& env) {
    if (e.kind == ExprKind::Index && e.a && e.b && isNativeIntExpr(*e.b)) {
        std::string obj = expr(*e.a, env);
        std::string raw = nativeIntExpr(*e.b);
        std::string truth = temp();
        emit(truth + " =l call $p_index_int_truthy(l " + obj + ", l " + raw + ")");
        return truth;
    }
    std::string left = nativeIntExpr(*e.a), right = nativeIntExpr(*e.b), value = temp();
    const std::string op = e.op == "==" ? "ceql" : e.op == "!=" ? "cnel" : e.op == "<" ? "csltl" :
                           e.op == "<=" ? "cslel" : e.op == ">" ? "csgtl" : "csgel";
    emit(value + " =l " + op + " " + left + ", " + right);
    return value;
}

bool DynamicCodegen::constIntExprValue(const Expr& e, long long& out) const {
    if (e.kind == ExprKind::IntLit) { out = e.intVal; return true; }
    if (e.kind == ExprKind::Paren) return constIntExprValue(*e.a, out);
    if (e.kind == ExprKind::Ident) {
        auto found = constIntValues_.find(e.name);
        if (found == constIntValues_.end()) return false;
        out = found->second;
        return true;
    }
    long long a = 0, b = 0;
    if (e.kind == ExprKind::Unary && constIntExprValue(*e.a, a)) {
        unsigned long long ua = (unsigned long long)a;
        if (e.op == "-") { out = (long long)(0ULL - ua); return true; }
        if (e.op == "~") { out = (long long)~ua; return true; }
        return false;
    }
    if (e.kind != ExprKind::Binary || !constIntExprValue(*e.a, a) || !constIntExprValue(*e.b, b)) return false;
    unsigned long long ua = (unsigned long long)a, ub = (unsigned long long)b;
    if (e.op == "+") { out = (long long)(ua + ub); return true; }
    if (e.op == "-") { out = (long long)(ua - ub); return true; }
    if (e.op == "*") { out = (long long)(ua * ub); return true; }
    if (e.op == "&") { out = (long long)(ua & ub); return true; }
    if (e.op == "|") { out = (long long)(ua | ub); return true; }
    if (e.op == "^") { out = (long long)(ua ^ ub); return true; }
    if (e.op == "<<") { out = (long long)(ua << (ub & 63ULL)); return true; }
    if (e.op == ">>") { out = (long long)(a >> (ub & 63ULL)); return true; }
    if (e.op == "/" || e.op == "%") {
        if (b == 0) return false;
        if (a == LLONG_MIN && b == -1) { out = e.op == "/" ? a : 0; return true; }
        out = e.op == "/" ? a / b : a % b;
        return true;
    }
    return false;
}

/* Literal facts: `const` bindings (deep-frozen at runtime, so no escape or
   alias can change them) and the deduced equivalent -- a binding assigned
   exactly once in the whole program from a literal and never mutated,
   escaped, captured, or read before that assignment. Either way the
   contents are fixed at the seeding statement, so integer fields/elements
   and lengths may fold to compile-time constants. Any doubt disqualifies. */
void DynamicCodegen::discoverLiteralFacts(const FuncDef& fn) {
    constIntValues_.clear();
    literalMapIntFields_.clear();
    literalListIntValues_.clear();
    literalLengths_.clear();
    if (fn.tryArm) return;
    if (containsDynamicGlobalsInStmts(fn.body)) return;
    bool hasTry = false;
    std::function<void(const std::vector<StmtPtr>&)> scanTry = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) {
            if (stmt->kind == StmtKind::Try) hasTry = true;
            scanTry(stmt->body);
            scanTry(stmt->elseBody);
            scanTry(stmt->finallyBody);
        }
    };
    scanTry(fn.body);
    if (hasTry) return;

    /* Program-wide binding counts: a candidate name must be bound exactly
       once (its seeding statement) anywhere in the program. */
    std::map<std::string, int> bindingCounts;
    std::function<void(const FuncDef&)> countFunc;
    std::function<void(const Expr&)> countExpr;
    std::function<void(const std::vector<StmtPtr>&)> countStmts;
    countExpr = [&](const Expr& e) {
        for (const auto& clause : e.comprehension) {
            for (const auto& target : clause.targets) bindingCounts[target]++;
            if (clause.iterable) countExpr(*clause.iterable);
            for (const auto& filter : clause.filters) if (filter) countExpr(*filter);
        }
        if (e.a) countExpr(*e.a);
        if (e.b) countExpr(*e.b);
        for (const auto& arg : e.args) if (arg) countExpr(*arg);
        for (const auto& part : e.strParts) if (part.expr) countExpr(*part.expr);
        if (e.function) countFunc(*e.function);
    };
    countStmts = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) {
            if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                stmt->target && stmt->target->kind == ExprKind::Ident) bindingCounts[stmt->target->name]++;
            if (stmt->kind == StmtKind::For) {
                if (!stmt->name.empty()) bindingCounts[stmt->name]++;
                if (!stmt->name2.empty()) bindingCounts[stmt->name2]++;
            }
            if (stmt->kind == StmtKind::Destructure)
                for (const auto& name : stmt->names) bindingCounts[name]++;
            if (stmt->kind == StmtKind::Try && !stmt->catchName.empty()) bindingCounts[stmt->catchName]++;
            if (stmt->expr) countExpr(*stmt->expr);
            if (stmt->expr2) countExpr(*stmt->expr2);
            if (stmt->target) countExpr(*stmt->target);
            countStmts(stmt->body);
            countStmts(stmt->elseBody);
            countStmts(stmt->finallyBody);
        }
    };
    countFunc = [&](const FuncDef& func) {
        for (const auto& param : func.params) bindingCounts[param.name]++;
        countStmts(func.body);
    };
    for (const auto& func : program_.funcs) {
        countFunc(func);
        if (!func.extension) bindingCounts[func.name]++;
    }

    static const std::set<std::string> builtinNames = {
        "range", "print", "puts", "len", "str", "int", "float", "push", "pop",
        "type", "copy", "globals", "sort", "reverse", "slice", "concat",
        "indexOf", "has", "join", "map", "filter", "reduce", "any", "all",
        "sum", "min", "max", "keys", "values", "delete", "merge", "get",
        "split", "trim", "replace", "startsWith", "endsWith", "toLower",
        "toUpper", "repeat", "substring", "ord", "chr", "abs", "floor",
        "ceil", "round", "sqrt", "pow", "warn", "error", "throw", "memoryStats", "ErrorType"
    };

    std::map<const Stmt*, int> seq;
    int seqCounter = 0;
    std::function<void(const std::vector<StmtPtr>&)> assignSeq = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) {
            seq[stmt.get()] = seqCounter++;
            assignSeq(stmt->body);
            assignSeq(stmt->elseBody);
            assignSeq(stmt->finallyBody);
        }
    };
    assignSeq(fn.body);

    auto rootOf = [](const Expr& e) {
        std::function<std::string(const Expr&)> walk = [&](const Expr& cur) -> std::string {
            if (cur.kind == ExprKind::Paren && cur.a) return walk(*cur.a);
            if (cur.kind == ExprKind::Ident) return cur.name;
            if ((cur.kind == ExprKind::Field || cur.kind == ExprKind::Index) && cur.a) return walk(*cur.a);
            return std::string();
        };
        return walk(e);
    };

    auto scanOk = [&](const Stmt* cand, const std::string& name, bool candConst) {
        bool ok = true;
        int candSeq = seq.count(cand) ? seq.at(cand) : 0;
        std::function<void(const Expr&, int, bool, bool, bool)> scanExpr;
        std::function<void(const std::vector<StmtPtr>&, bool, bool)> scanStmts;
        scanExpr = [&](const Expr& e, int stmtSeq, bool inClosure, bool otherFn, bool escape) {
            if (!ok) return;
            if (e.kind == ExprKind::Ident && e.name == name) {
                if (otherFn || inClosure || stmtSeq <= candSeq) ok = false;
                else if (escape && !candConst) ok = false;
                return;
            }
            if (e.kind == ExprKind::FunctionLit && e.function) {
                scanStmts(e.function->body, true, otherFn);
                return;
            }
            if (e.kind == ExprKind::ListComp || e.kind == ExprKind::DictComp) {
                for (const auto& clause : e.comprehension) {
                    for (const auto& target : clause.targets) if (target == name) ok = false;
                    if (clause.iterable) scanExpr(*clause.iterable, stmtSeq, inClosure, otherFn, escape);
                    for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, stmtSeq, inClosure, otherFn, escape);
                }
                if (e.a) scanExpr(*e.a, stmtSeq, inClosure, otherFn, true);
                if (e.kind == ExprKind::DictComp && e.b) scanExpr(*e.b, stmtSeq, inClosure, otherFn, true);
                return;
            }
            if (e.kind == ExprKind::Call) {
                if (e.a && e.a->kind == ExprKind::Field && e.a->a && e.a->name == "copy") {
                    scanExpr(*e.a->a, stmtSeq, inClosure, otherFn, escape);
                } else if (e.a) {
                    scanExpr(*e.a, stmtSeq, inClosure, otherFn, true);
                }
                bool safeCall = !e.a && stableBuiltins_.count(e.name) &&
                                !inlineIntShadowedNames_.count(e.name) &&
                                (e.name == "print" || e.name == "puts" || e.name == "len" ||
                                 e.name == "str" || e.name == "int" || e.name == "float" || e.name == "type");
                for (const auto& arg : e.args) if (arg) scanExpr(*arg, stmtSeq, inClosure, otherFn, safeCall ? false : true);
                return;
            }
            bool childEscape = escape || e.kind == ExprKind::ArrayLit || e.kind == ExprKind::MapLit;
            if (e.a) scanExpr(*e.a, stmtSeq, inClosure, otherFn, childEscape);
            if (e.b) scanExpr(*e.b, stmtSeq, inClosure, otherFn, childEscape);
            for (const auto& arg : e.args) if (arg) scanExpr(*arg, stmtSeq, inClosure, otherFn, childEscape);
            for (const auto& part : e.strParts) if (part.expr) scanExpr(*part.expr, stmtSeq, inClosure, otherFn, escape);
            for (const auto& clause : e.comprehension) {
                if (clause.iterable) scanExpr(*clause.iterable, stmtSeq, inClosure, otherFn, escape);
                for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, stmtSeq, inClosure, otherFn, escape);
            }
        };
        scanStmts = [&](const std::vector<StmtPtr>& stmts, bool inClosure, bool otherFn) {
            for (const auto& stmt : stmts) {
                if (!ok) return;
                int mySeq = (inClosure || otherFn) ? INT_MAX : (seq.count(stmt.get()) ? seq.at(stmt.get()) : INT_MAX);
                if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) && stmt->target) {
                    if (!candConst && rootOf(*stmt->target) == name && stmt.get() != cand) ok = false;
                    if (stmt.get() == cand) {
                        if (stmt->expr) scanExpr(*stmt->expr, mySeq, inClosure, otherFn, false);
                    } else {
                        if (stmt->expr) {
                            const Expr* rhs = stmt->expr.get();
                            while (rhs && rhs->kind == ExprKind::Paren) rhs = rhs->a.get();
                            if (rhs && rhs->kind == ExprKind::Ident && rhs->name == name) {
                                if (!candConst) ok = false;
                                scanExpr(*stmt->expr, mySeq, inClosure, otherFn, false);
                            } else scanExpr(*stmt->expr, mySeq, inClosure, otherFn, false);
                        }
                        if (stmt->target->kind != ExprKind::Ident)
                            scanExpr(*stmt->target, mySeq, inClosure, otherFn, false);
                    }
                } else if (stmt->kind == StmtKind::Destructure) {
                    for (const auto& targetName : stmt->names) if (targetName == name) ok = false;
                    if (stmt->expr) scanExpr(*stmt->expr, mySeq, inClosure, otherFn, false);
                } else if (stmt->kind == StmtKind::For) {
                    if (stmt->name == name || stmt->name2 == name) ok = false;
                    if (stmt->expr) scanExpr(*stmt->expr, mySeq, inClosure, otherFn, false);
                    if (stmt->expr2) scanExpr(*stmt->expr2, mySeq, inClosure, otherFn, false);
                } else {
                    if (stmt->expr) scanExpr(*stmt->expr, mySeq, inClosure, otherFn, false);
                    if (stmt->expr2) scanExpr(*stmt->expr2, mySeq, inClosure, otherFn, false);
                    if (stmt->target) scanExpr(*stmt->target, mySeq, inClosure, otherFn, false);
                }
                scanStmts(stmt->body, inClosure, otherFn);
                scanStmts(stmt->elseBody, inClosure, otherFn);
                scanStmts(stmt->finallyBody, inClosure, otherFn);
            }
        };
        scanStmts(fn.body, false, false);
        for (const auto& func : program_.funcs)
            if (&func != &fn) scanStmts(func.body, false, true);
        return ok;
    };

    for (const auto& stmtPtr : fn.body) {
        const Stmt& s = *stmtPtr;
        if (s.kind != StmtKind::Assign || !s.target || s.target->kind != ExprKind::Ident || !s.expr) continue;
        const std::string& name = s.target->name;
        if (builtinNames.count(name)) continue;
        if (bindingCounts[name] != 1) continue;
        long long intValue = 0;
        bool hasInt = constIntExprValue(*s.expr, intValue);
        std::vector<long long> listValues;
        bool hasList = false;
        if (!hasInt && s.expr->kind == ExprKind::ArrayLit) {
            bool all = true;
            for (const auto& arg : s.expr->args) {
                long long value = 0;
                if (!constIntExprValue(*arg, value)) { all = false; break; }
                listValues.push_back(value);
            }
            hasList = all;
        }
        std::map<std::string, long long> mapFields;
        if (s.expr->kind == ExprKind::MapLit) {
            for (size_t i = 0; i < s.expr->args.size() && i < s.expr->fieldNames.size(); ++i) {
                long long value = 0;
                if (constIntExprValue(*s.expr->args[i], value)) mapFields[s.expr->fieldNames[i]] = value;
            }
        }
        bool hasMap = !mapFields.empty();
        bool hasLen = false;
        long long lenValue = 0;
        if (s.expr->kind == ExprKind::ArrayLit) { hasLen = true; lenValue = (long long)s.expr->args.size(); }
        else if (s.expr->kind == ExprKind::MapLit) {
            std::set<std::string> uniq(s.expr->fieldNames.begin(), s.expr->fieldNames.end());
            hasLen = true; lenValue = (long long)uniq.size();
        } else if (s.expr->kind == ExprKind::StringLit) {
            bool literal = true;
            long long total = 0;
            for (const auto& part : s.expr->strParts) {
                if (part.expr) literal = false;
                total += (long long)part.text.size();
            }
            if (literal) { hasLen = true; lenValue = total; }
        }
        if (!hasInt && !hasList && !hasMap && !hasLen) continue;
        if (!scanOk(&s, name, s.isConst)) continue;
        if (hasInt) constIntValues_[name] = intValue;
        if (hasList) literalListIntValues_[name] = listValues;
        if (hasMap) literalMapIntFields_[name] = mapFields;
        if (hasLen) literalLengths_[name] = lenValue;
    }
}

void DynamicCodegen::discoverNativeIntLocals(const FuncDef& fn) {
    // Keep proven integer-only locals unboxed in QBE slots. The scan rejects
    // captures, observable environment access, shadowing, and assignments that
    // could change type; uncertain values stay on the dynamic PValue path.
    nativeIntVars_.clear(); nativeIntSlots_.clear();
    auto integerSeed = [](const Expr& e) {
        return e.kind == ExprKind::IntLit || (e.kind == ExprKind::Unary && e.op == "-" && e.a && e.a->kind == ExprKind::IntLit);
    };
    for (const auto& stmt : fn.body)
        if (stmt->kind == StmtKind::Assign && !stmt->isConst && stmt->target && stmt->target->kind == ExprKind::Ident &&
            stmt->expr && (integerSeed(*stmt->expr) || isIntAnn(stmt->typeAnn) || constIntValues_.count(stmt->target->name)))
            nativeIntVars_.insert(stmt->target->name);

    /* A private integer assigned once inside an if arm can be unboxed when
       all its reads occur after that assignment in the same arm. This covers
       temporaries such as a sieve's `multiple = p * p` without exposing an
       uninitialized slot outside the arm or changing the child environment. */
    std::map<std::string, int> plainWrites;
    std::set<std::string> otherBindings;
    std::function<void(const std::vector<StmtPtr>&)> countBindings = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& st : stmts) {
            if (st->kind == StmtKind::Assign && st->target && st->target->kind == ExprKind::Ident)
                plainWrites[st->target->name]++;
            if (st->kind == StmtKind::For) {
                otherBindings.insert(st->name);
                if (!st->name2.empty()) otherBindings.insert(st->name2);
            }
            if (st->kind == StmtKind::Destructure)
                for (const auto& name : st->names) otherBindings.insert(name);
            if (st->kind == StmtKind::Try && !st->catchName.empty()) otherBindings.insert(st->catchName);
            countBindings(st->body); countBindings(st->elseBody); countBindings(st->finallyBody);
        }
    };
    countBindings(fn.body);
    for (const auto& p : fn.params) otherBindings.insert(p.name);
    auto exprUsesName = [&](const Expr& e, const std::string& name) {
        std::function<bool(const Expr&)> uses = [&](const Expr& v) -> bool {
            if (v.kind == ExprKind::Ident && v.name == name) return true;
            if (v.kind == ExprKind::Call && !v.a && v.name == name) return true;
            if (v.a && uses(*v.a)) return true;
            if (v.b && uses(*v.b)) return true;
            for (const auto& a : v.args) if (a && uses(*a)) return true;
            for (const auto& part : v.strParts) if (part.expr && uses(*part.expr)) return true;
            for (const auto& c : v.comprehension) {
                for (const auto& target : c.targets) if (target == name) return true;
                if (c.iterable && uses(*c.iterable)) return true;
                for (const auto& filter : c.filters) if (filter && uses(*filter)) return true;
            }
            if (v.function) {
                std::function<bool(const std::vector<StmtPtr>&)> bodyUses = [&](const std::vector<StmtPtr>& stmts) -> bool {
                    for (const auto& st : stmts) {
                        if ((st->expr && uses(*st->expr)) || (st->expr2 && uses(*st->expr2)) ||
                            (st->target && uses(*st->target)) || bodyUses(st->body) || bodyUses(st->elseBody) || bodyUses(st->finallyBody)) return true;
                    }
                    return false;
                };
                if (bodyUses(v.function->body)) return true;
            }
            return false;
        };
        return uses(e);
    };
    std::vector<std::pair<const Stmt*, const std::vector<StmtPtr>*>> nestedSeeds;
    std::function<void(const std::vector<StmtPtr>&)> findNested = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& st : stmts) {
            if (st->kind == StmtKind::If) {
                for (const auto* branch : {&st->body, &st->elseBody})
                    for (const auto& sub : *branch)
                        if (sub->kind == StmtKind::Assign && !sub->isConst && sub->target &&
                            sub->target->kind == ExprKind::Ident && sub->expr &&
                            plainWrites[sub->target->name] == 1 && !otherBindings.count(sub->target->name))
                            nestedSeeds.emplace_back(sub.get(), branch);
            }
            findNested(st->body); findNested(st->elseBody); findNested(st->finallyBody);
        }
    };
    findNested(fn.body);
    auto safeNestedReads = [&](const Stmt* assignment, const std::vector<StmtPtr>* branch) {
        const std::string& name = assignment->target->name;
        std::function<bool(const std::vector<StmtPtr>&, bool)> walk = [&](const std::vector<StmtPtr>& stmts, bool allowed) -> bool {
            bool after = false;
            for (const auto& st : stmts) {
                if (st.get() == assignment) {
                    if (st->expr && exprUsesName(*st->expr, name)) return false;
                    after = true;
                    continue;
                }
                const bool available = allowed || (&stmts == branch && after);
                if (!available && ((st->expr && exprUsesName(*st->expr, name)) ||
                                   (st->expr2 && exprUsesName(*st->expr2, name)) ||
                                   (st->target && exprUsesName(*st->target, name)))) return false;
                if (!walk(st->body, available) || !walk(st->elseBody, available) || !walk(st->finallyBody, available)) return false;
            }
            return true;
        };
        return walk(fn.body, false);
    };
    bool addedNested;
    do {
        addedNested = false;
        for (const auto& seed : nestedSeeds) {
            const std::string& name = seed.first->target->name;
            if (nativeIntVars_.count(name)) continue;
            if (!safeNestedReads(seed.first, seed.second) || !isNativeIntExpr(*seed.first->expr)) continue;
            nativeIntVars_.insert(name);
            addedNested = true;
        }
    } while (addedNested);

    static const std::set<std::string> builtins = {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"};
    for (const auto& param : fn.params) {
        nativeIntVars_.erase(param.name);
        if (!hasDefaults(fn) && !param.isConst && (isIntAnn(param.typeAnn) || emitIntegerSpecialization_))
            nativeIntVars_.insert(param.name);
    }
    for (const auto& builtin : builtins) nativeIntVars_.erase(builtin);
    for (const auto& function : program_.funcs) nativeIntVars_.erase(function.name);
    if (emitIntegerSpecialization_) {
        bool added;
        do {
            added = false;
            for (const auto& stmt : fn.body) {
                if (stmt->kind == StmtKind::Assign && !stmt->isConst && stmt->target && stmt->target->kind == ExprKind::Ident &&
                    stmt->expr && !nativeIntVars_.count(stmt->target->name) && isNativeIntExpr(*stmt->expr))
                    added |= nativeIntVars_.insert(stmt->target->name).second;
            }
        } while (added);
    }

    const bool sharesGlobalEnvironment = program_.scriptMode && fn.name == "main";
    bool observesEnvironment = false;
    std::function<void(const Expr&, const FuncDef&, bool)> visitExpr;
    std::function<void(const std::vector<StmtPtr>&, const FuncDef&, bool)> visitStmts;
    visitExpr = [&](const Expr& e, const FuncDef& owner, bool inClosure) {
        if ((e.kind == ExprKind::Ident && e.name == "globals") ||
            (e.kind == ExprKind::Call && e.name == "globals")) observesEnvironment = true;
        if (e.kind == ExprKind::Ident && (&owner != &fn || inClosure) && nativeIntVars_.count(e.name)) {
            const bool isOwnerParameter = std::any_of(owner.params.begin(), owner.params.end(),
                [&](const Param& param) { return param.name == e.name; });
            if (!isOwnerParameter) nativeIntVars_.erase(e.name);
        }
        // A task launched from the script entry can inspect or mutate its shared
        // global environment. A regular function call gets a fresh local frame;
        // its private locals do not become shared merely because it spawns work.
        if (sharesGlobalEnvironment && e.kind == ExprKind::Unary &&
            (e.op == "spawn" || e.op == "parallel")) observesEnvironment = true;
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
            visitStmts(stmt->finallyBody, owner, inClosure);
        }
    };
    if (sharesGlobalEnvironment) {
        // Script locals live in the globally visible environment, so account
        // for every function that could inspect or mutate them.
        for (const auto& function : program_.funcs) visitStmts(function.body, function, false);
    } else {
        // A function invocation owns a fresh frame. Only nested closures can
        // capture it, and those are visited recursively by visitExpr above.
        visitStmts(fn.body, fn, false);
    }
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
                if (stmt->kind == StmtKind::For && stmt->numericFor) {
                    auto savedBindings = nativeIntBindings_;
                    nativeIntBindings_[stmt->name] = "0"; // numeric-for values are always integers
                    validateWrites(stmt->body);
                    nativeIntBindings_ = std::move(savedBindings);
                    validateWrites(stmt->elseBody);
                } else {
                    validateWrites(stmt->body); validateWrites(stmt->elseBody);
                }
            }
        };
        validateWrites(fn.body);
        changed = nativeIntVars_.size() != oldSize;
    }
    if (nativeIntVars_.empty()) return;

    std::set<std::string> initialized;
    for (const auto& param : fn.params)
        if (nativeIntVars_.count(param.name) && (emitIntegerSpecialization_ || isIntAnn(param.typeAnn)))
            initialized.insert(param.name);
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

void DynamicCodegen::discoverNativeValueLocals(const FuncDef& fn) {
    nativeValueVars_.clear();
    nativeMapVars_.clear();
    if (!program_.scriptMode || fn.name != "main") return;
    std::map<std::string, const Stmt*> seeds;
    for (const auto& stmt : fn.body) {
        if (stmt->kind == StmtKind::Assign && stmt->target && stmt->target->kind == ExprKind::Ident && stmt->expr &&
            (stmt->expr->kind == ExprKind::ArrayLit || stmt->expr->kind == ExprKind::MapLit))
            seeds.emplace(stmt->target->name, stmt.get());
    }
    for (const auto& [name, seed] : seeds) {
        if (fn.body.empty() || fn.body.front().get() != seed) continue;
        bool safe = true;
        std::function<void(const std::vector<StmtPtr>&, const FuncDef*, bool)> scanStmts;
        std::function<void(const Expr&, const FuncDef*, bool)> scanExpr;
        scanExpr = [&](const Expr& root, const FuncDef* owner, bool inClosure) {
            if (root.kind == ExprKind::Ident && root.name == name && (owner != &fn || inClosure)) safe = false;
            if (root.kind == ExprKind::Call && root.a && root.a->kind == ExprKind::Field && root.a->a &&
                root.a->a->kind == ExprKind::Ident && root.a->a->name == name)
                for (const auto& extension : program_.funcs) if (extension.extension && extension.name == root.a->name) safe = false;
            for (const auto& clause : root.comprehension)
                for (const auto& target : clause.targets) if (target == name) safe = false;
            if (root.a) scanExpr(*root.a, owner, inClosure);
            if (root.b) scanExpr(*root.b, owner, inClosure);
            for (const auto& arg : root.args) if (arg) scanExpr(*arg, owner, inClosure);
            for (const auto& part : root.strParts) if (part.expr) scanExpr(*part.expr, owner, inClosure);
            for (const auto& clause : root.comprehension) {
                if (clause.iterable) scanExpr(*clause.iterable, owner, inClosure);
                for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, owner, inClosure);
            }
            if (root.function) {
                for (const auto& param : root.function->params) if (param.name == name) safe = false;
                scanStmts(root.function->body, owner, true);
            }
        };
        scanStmts = [&](const std::vector<StmtPtr>& stmts, const FuncDef* owner, bool inClosure) {
            for (const auto& stmt : stmts) {
                if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                    stmt->target && stmt->target->kind == ExprKind::Ident && stmt->target->name == name && stmt.get() != seed) safe = false;
                if (stmt->kind == StmtKind::For && (stmt->name == name || stmt->name2 == name)) safe = false;
                if (stmt->kind == StmtKind::Destructure)
                    for (const auto& target : stmt->names) if (target == name) safe = false;
                if (stmt->expr && containsDynamicGlobals(*stmt->expr)) safe = false;
                if (stmt->expr2 && containsDynamicGlobals(*stmt->expr2)) safe = false;
                if (stmt->expr) scanExpr(*stmt->expr, owner, inClosure);
                if (stmt->expr2) scanExpr(*stmt->expr2, owner, inClosure);
                if (stmt->target && !(stmt.get() == seed && stmt->target->kind == ExprKind::Ident))
                    scanExpr(*stmt->target, owner, inClosure);
                scanStmts(stmt->body, owner, inClosure);
                scanStmts(stmt->elseBody, owner, inClosure);
                scanStmts(stmt->finallyBody, owner, inClosure);
            }
        };
        scanExpr(*seed->expr, nullptr, false);
        if (!safe) continue;
        scanStmts(fn.body, &fn, false);
        for (const auto& other : program_.funcs) if (&other != &fn) scanStmts(other.body, &other, false);
        if (safe && !seed->isConst) {
            nativeValueVars_.insert(name);
            if (seed->expr->kind == ExprKind::MapLit) nativeMapVars_.insert(name);
        }
    }

    /* For a private, non-escaping script map with one top-level write to a
       literal string key, retain immutable integer fields as compile-time
       facts. This is deliberately narrow: aliases, dynamic keys, nested writes,
       and closures all force the ordinary map lookup path. */
    staticMapIntFields_.clear();
    if (!program_.scriptMode || fn.name != "main") return;
    auto literalKey = [](const Expr& e, std::string& key) {
        if (e.kind != ExprKind::StringLit) return false;
        key.clear();
        for (const auto& part : e.strParts) {
            if (part.expr) return false;
            key += part.text;
        }
        return true;
    };
    auto literalInt = [](const Expr& e, long long& value) {
        if (e.kind == ExprKind::IntLit) { value = e.intVal; return true; }
        if (e.kind == ExprKind::Unary && e.op == "-" && e.a && e.a->kind == ExprKind::IntLit) {
            value = -e.a->intVal; return true;
        }
        return false;
    };
    for (const auto& name : nativeMapVars_) {
        std::map<std::string, long long> fieldValues;
        std::map<std::string, int> writes;
        std::set<std::string> initializedFields;
        bool safe = true;
        std::function<void(const Expr&, bool)> inspectExpr;
        inspectExpr = [&](const Expr& e, bool permittedMapBase) {
            if (e.kind == ExprKind::Ident && e.name == name) {
                if (!permittedMapBase) safe = false;
                return;
            }
            if (e.kind == ExprKind::Index && e.a && e.a->kind == ExprKind::Ident && e.a->name == name) {
                std::string key;
                if (!e.b || !literalKey(*e.b, key) || !initializedFields.count(key)) { safe = false; return; }
                return;
            }
            if (e.a) inspectExpr(*e.a, false);
            if (e.b) inspectExpr(*e.b, false);
            for (const auto& arg : e.args) if (arg) inspectExpr(*arg, false);
            for (const auto& part : e.strParts) if (part.expr) inspectExpr(*part.expr, false);
            for (const auto& clause : e.comprehension) {
                if (clause.iterable) inspectExpr(*clause.iterable, false);
                for (const auto& filter : clause.filters) if (filter) inspectExpr(*filter, false);
            }
            if (e.function) safe = false;
        };
        std::function<void(const std::vector<StmtPtr>&, int)> inspectStmts;
        inspectStmts = [&](const std::vector<StmtPtr>& stmts, int depth) {
            for (const auto& st : stmts) {
                if (st->target && st->target->kind == ExprKind::Index && st->target->a &&
                    st->target->a->kind == ExprKind::Ident && st->target->a->name == name) {
                    std::string key;
                    long long value;
                    if (depth != 0 || !st->target->b || !literalKey(*st->target->b, key) ||
                        !st->expr || !literalInt(*st->expr, value) || ++writes[key] != 1) safe = false;
                    else { fieldValues[key] = value; initializedFields.insert(key); }
                    inspectExpr(*st->target->b, false);
                } else if (st->target) {
                    const bool mapSeed = st->target->kind == ExprKind::Ident && st->target->name == name &&
                        st->expr && st->expr->kind == ExprKind::MapLit && depth == 0;
                    if (!mapSeed) inspectExpr(*st->target, false);
                    if (st->target->kind == ExprKind::Ident && st->target->name == name && !mapSeed) safe = false;
                }
                if (st->expr) inspectExpr(*st->expr, false);
                if (st->expr2) inspectExpr(*st->expr2, false);
                inspectStmts(st->body, depth + 1);
                inspectStmts(st->elseBody, depth + 1);
                inspectStmts(st->finallyBody, depth + 1);
            }
        };
        inspectStmts(fn.body, 0);
        if (!safe) continue;
        for (const auto& [key, value] : fieldValues) {
            if (writes[key] == 1) staticMapIntFields_[name][key] = value;
        }
    }
}

void DynamicCodegen::discoverStringBuilders(const FuncDef& fn) {
    stringBuilderVars_.clear();
    if (!program_.scriptMode || fn.name != "main" || fn.body.empty()) return;
    const Stmt* seed = fn.body.front().get();
    if (seed->kind != StmtKind::Assign || !seed->target || seed->target->kind != ExprKind::Ident ||
        !seed->expr || seed->expr->kind != ExprKind::StringLit) return;
    const std::string name = seed->target->name;
    auto literalString = [](const Expr& e) {
        if (e.kind != ExprKind::StringLit) return false;
        for (const auto& part : e.strParts) if (part.expr) return false;
        return true;
    };
    auto appendAssignment = [&](const Stmt& stmt) {
        if (stmt.kind != StmtKind::Assign || !stmt.target || stmt.target->kind != ExprKind::Ident || stmt.target->name != name ||
            !stmt.expr || stmt.expr->kind != ExprKind::Binary || (stmt.expr->op != ".." && stmt.expr->op != "+") ||
            !stmt.expr->a || stmt.expr->a->kind != ExprKind::Ident || stmt.expr->a->name != name || !stmt.expr->b) return false;
        return literalString(*stmt.expr->b);
    };
    std::set<std::string> builtinNames = {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"};
    for (const auto& fnDef : program_.funcs) if (fnDef.name == name) return;
    if (builtinNames.count(name)) return;
    bool safe = true;
    std::function<void(const std::vector<StmtPtr>&, const FuncDef*, bool)> scanStmts;
    std::function<void(const Expr&, const FuncDef*, bool, bool)> scanExpr;
    scanExpr = [&](const Expr& expr, const FuncDef* owner, bool inClosure, bool mayAlias) {
        if (expr.kind == ExprKind::Ident && expr.name == name && (owner != &fn || inClosure || mayAlias)) safe = false;
        if (expr.kind == ExprKind::Call) {
            static const std::set<std::string> byValueBuiltins = {"print", "puts", "range", "len", "str", "int", "float", "type"};
            const bool safeByValueCall = byValueBuiltins.count(expr.name) && stableBuiltins_.count(expr.name);
            if (expr.name == name) safe = false;
            if (expr.a && expr.a->kind == ExprKind::Field && expr.a->a && expr.a->a->kind == ExprKind::Ident && expr.a->a->name == name)
                safe = false;
            if (expr.a) scanExpr(*expr.a, owner, inClosure, mayAlias);
            for (const auto& arg : expr.args) if (arg) scanExpr(*arg, owner, inClosure, mayAlias || !safeByValueCall);
        } else {
            if (expr.a) scanExpr(*expr.a, owner, inClosure, mayAlias);
            for (const auto& arg : expr.args) if (arg) scanExpr(*arg, owner, inClosure, mayAlias);
        }
        if (expr.b) scanExpr(*expr.b, owner, inClosure, mayAlias);
        for (const auto& part : expr.strParts) if (part.expr) scanExpr(*part.expr, owner, inClosure, mayAlias);
        for (const auto& clause : expr.comprehension) {
            for (const auto& target : clause.targets) if (target == name) safe = false;
            if (clause.iterable) scanExpr(*clause.iterable, owner, inClosure, mayAlias);
            for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, owner, inClosure, mayAlias);
        }
        if (expr.function) {
            for (const auto& param : expr.function->params) if (param.name == name) safe = false;
            scanStmts(expr.function->body, owner, true);
        }
    };
    scanStmts = [&](const std::vector<StmtPtr>& stmts, const FuncDef* owner, bool inClosure) {
        for (const auto& stmt : stmts) {
            if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                stmt->target && stmt->target->kind == ExprKind::Ident && stmt->target->name == name &&
                stmt.get() != seed && !appendAssignment(*stmt)) safe = false;
            if (stmt->kind == StmtKind::For && (stmt->name == name || stmt->name2 == name)) safe = false;
            if (stmt->kind == StmtKind::Destructure)
                for (const auto& target : stmt->names) if (target == name) safe = false;
            if ((stmt->expr && containsDynamicGlobals(*stmt->expr)) ||
                (stmt->expr2 && containsDynamicGlobals(*stmt->expr2)) ||
                (stmt->target && containsDynamicGlobals(*stmt->target))) safe = false;
            /* Storing the built string in another binding may create an
               observable alias. Stable value-consuming builtins are safe:
               the builder materializes a snapshot for each argument. */
            const bool selfAppend = stmt.get() != seed &&
                (stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                stmt->target && stmt->target->kind == ExprKind::Ident && stmt->target->name == name &&
                appendAssignment(*stmt);
            bool exprMayAlias = !selfAppend;
            if (stmt->kind == StmtKind::ExprStmt && stmt->expr && stmt->expr->kind == ExprKind::Call &&
                stableBuiltins_.count(stmt->expr->name)) exprMayAlias = false;
            if (stmt->expr) scanExpr(*stmt->expr, owner, inClosure, exprMayAlias);
            if (stmt->expr2) scanExpr(*stmt->expr2, owner, inClosure, true);
            if (stmt->target && !(stmt.get() == seed && stmt->target->kind == ExprKind::Ident))
                scanExpr(*stmt->target, owner, inClosure, !selfAppend);
            scanStmts(stmt->body, owner, inClosure);
            scanStmts(stmt->elseBody, owner, inClosure);
        }
    };
    scanStmts(fn.body, &fn, false);
    for (const auto& other : program_.funcs) if (&other != &fn) scanStmts(other.body, &other, false);
    if (safe && !seed->isConst) stringBuilderVars_.insert(name);
}

void DynamicCodegen::discoverGuardedIntLocals(const FuncDef& fn) {
    guardedIntVars_.clear();
    if (!program_.scriptMode || fn.name != "main") return;
    std::set<std::string> builtinNames = {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"};
    std::set<std::string> functionNames;
    for (const auto& function : program_.funcs) functionNames.insert(function.name);
    std::map<std::string, const Stmt*> seeds;
    for (const auto& stmt : fn.body) {
        if (stmt->kind == StmtKind::Assign && !stmt->isConst && stmt->target && stmt->target->kind == ExprKind::Ident && stmt->expr &&
            (stmt->expr->kind == ExprKind::IntLit ||
             (stmt->expr->kind == ExprKind::Unary && stmt->expr->op == "-" && stmt->expr->a && stmt->expr->a->kind == ExprKind::IntLit)))
            seeds.emplace(stmt->target->name, stmt.get());
    }
    for (const auto& [name, seed] : seeds) {
        if (nativeIntVars_.count(name) || builtinNames.count(name) || functionNames.count(name)) continue;
        bool safe = true;
        std::function<void(const std::vector<StmtPtr>&, const FuncDef*, bool)> scanStmts;
        std::function<void(const Expr&, const FuncDef*, bool, bool)> scanExpr;
        scanExpr = [&](const Expr& root, const FuncDef* owner, bool inClosure, bool byRefContext) {
            if (root.kind == ExprKind::Ident && root.name == name) {
                if (owner != &fn || inClosure || byRefContext) safe = false;
            }
            for (const auto& clause : root.comprehension)
                for (const auto& target : clause.targets) if (target == name) safe = false;
            if (root.kind == ExprKind::Unary && (root.op == "spawn" || root.op == "parallel")) {
                if (root.a) scanExpr(*root.a, owner, inClosure, true);
                return;
            }
            if (root.kind == ExprKind::Call) {
                static const std::set<std::string> byValueBuiltins = {"print", "puts", "range", "len", "str", "int", "float", "type"};
                const bool argsMayAlias = !byValueBuiltins.count(root.name);
                if (root.a && root.a->kind == ExprKind::Field && root.a->a && root.a->a->kind == ExprKind::Ident && root.a->a->name == name)
                    safe = false;
                if (root.a) scanExpr(*root.a, owner, inClosure, byRefContext);
                for (const auto& arg : root.args) if (arg) scanExpr(*arg, owner, inClosure, byRefContext || argsMayAlias);
            } else {
                if (root.a) scanExpr(*root.a, owner, inClosure, byRefContext);
                for (const auto& arg : root.args) if (arg) scanExpr(*arg, owner, inClosure, byRefContext);
            }
            if (root.b) scanExpr(*root.b, owner, inClosure, byRefContext);
            for (const auto& part : root.strParts) if (part.expr) scanExpr(*part.expr, owner, inClosure, byRefContext);
            for (const auto& clause : root.comprehension) {
                if (clause.iterable) scanExpr(*clause.iterable, owner, inClosure, byRefContext);
                for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, owner, inClosure, byRefContext);
            }
            if (root.function) {
                for (const auto& param : root.function->params) if (param.name == name) safe = false;
                scanStmts(root.function->body, owner, true);
            }
        };
        scanStmts = [&](const std::vector<StmtPtr>& stmts, const FuncDef* owner, bool inClosure) {
            for (const auto& stmt : stmts) {
                if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                    stmt->target && stmt->target->kind == ExprKind::Ident && stmt->target->name == name) {
                    if (stmt.get() != seed && stmt->kind == StmtKind::CompoundAssign &&
                        stmt->op != "+=" && stmt->op != "-=" && stmt->op != "*=" && stmt->op != "%=" &&
                        stmt->op != "&=" && stmt->op != "|=" && stmt->op != "^=" && stmt->op != "<<=" && stmt->op != ">>=" ) safe = false;
                    if (owner != &fn || inClosure) safe = false;
                }
                if (stmt->kind == StmtKind::For && (stmt->name == name || stmt->name2 == name)) safe = false;
                if (stmt->kind == StmtKind::Destructure)
                    for (const auto& target : stmt->names) if (target == name) safe = false;
                if ((stmt->expr && containsDynamicGlobals(*stmt->expr)) ||
                    (stmt->expr2 && containsDynamicGlobals(*stmt->expr2)) ||
                    (stmt->target && containsDynamicGlobals(*stmt->target))) safe = false;
                if (stmt->expr) scanExpr(*stmt->expr, owner, inClosure, false);
                if (stmt->expr2) scanExpr(*stmt->expr2, owner, inClosure, false);
                if (stmt->target && !(stmt.get() == seed && stmt->target->kind == ExprKind::Ident))
                    scanExpr(*stmt->target, owner, inClosure, false);
                scanStmts(stmt->body, owner, inClosure);
                scanStmts(stmt->elseBody, owner, inClosure);
                scanStmts(stmt->finallyBody, owner, inClosure);
            }
        };
        scanStmts(fn.body, &fn, false);
        for (const auto& other : program_.funcs) if (&other != &fn) scanStmts(other.body, &other, false);
        if (safe) guardedIntVars_.insert(name);
    }
}

/* ---------- slotted params / loop locals ----------
   A name whose value is mirrored in a QBE slot reads as a plain load instead
   of an environment lookup (linear search + retain + resource push/pop).
   The environment cell is still written on every assignment, so lifetime,
   GC rooting, and any environment-mediated observation keep working exactly
   as before; the slot is only a cached pointer to the cell's current value.
   Eligibility is deliberately narrow:
   - parameters of ordinary functions (not extensions/variadics, not
     Int-annotated or integer-specialized, never captured by a closure,
     never a for/destructure/comprehension binding, never an extension
     receiver, and the function never observes globals());
   - a while/for-body local assigned exactly once, as a direct top-level
     statement of the loop body, read nowhere except in that body after
     that assignment (so the slot is always rewritten before it is read in
     an iteration, even though the iteration environment is reset). */
void DynamicCodegen::discoverSlotLocals(const FuncDef& fn) {
    paramSlotVars_.clear();
    paramNoEnvVars_.clear();
    loopSlotVars_.clear(); loopSlotBareVars_.clear();
    rootSlotVars_.clear();
    frameless_ = false;
    if (emitIntegerSpecialization_ || fn.extension || fn.variadic || fn.tryArm) return;
    if (containsDynamicGlobalsInStmts(fn.body)) return;

    std::set<std::string> forbiddenNames = {"print", "puts", "range", "len", "str", "int",
                                            "float", "push", "pop", "type", "globals", "..."};
    for (const auto& f : program_.funcs) forbiddenNames.insert(f.name);
    std::set<std::string> paramNames;
    for (const auto& param : fn.params) paramNames.insert(param.name);

    std::set<std::string> boundNames;   /* for/destructure/comprehension/catch bindings anywhere */
    std::set<std::string> closureNames; /* identifiers mentioned inside any function literal */
    std::set<std::string> refNames;     /* extension-method receivers */
    std::function<void(const Expr&, bool)> scanExpr;
    std::function<void(const Stmt&, bool)> scanStmt;
    std::function<void(const std::vector<StmtPtr>&, bool)> scanStmts;
    scanExpr = [&](const Expr& e, bool inClosure) {
        if (e.kind == ExprKind::Ident && inClosure) closureNames.insert(e.name);
        if (e.kind == ExprKind::Call) {
            if (inClosure && !e.a && !e.name.empty()) closureNames.insert(e.name);
            if (e.a && e.a->kind == ExprKind::Field && e.a->a && e.a->a->kind == ExprKind::Ident)
                for (const auto& ext : program_.funcs)
                    if (ext.extension && ext.name == e.a->name) refNames.insert(e.a->a->name);
        }
        for (const auto& clause : e.comprehension)
            for (const auto& target : clause.targets) boundNames.insert(target);
        if (e.a) scanExpr(*e.a, inClosure);
        if (e.b) scanExpr(*e.b, inClosure);
        for (const auto& arg : e.args) if (arg) scanExpr(*arg, inClosure);
        for (const auto& part : e.strParts) if (part.expr) scanExpr(*part.expr, inClosure);
        for (const auto& clause : e.comprehension) {
            if (clause.iterable) scanExpr(*clause.iterable, inClosure);
            for (const auto& filter : clause.filters) if (filter) scanExpr(*filter, inClosure);
        }
        if (e.function) scanStmts(e.function->body, true);
    };
    scanStmt = [&](const Stmt& s, bool inClosure) {
        if (s.kind == StmtKind::For) {
            boundNames.insert(s.name);
            if (!s.name2.empty()) boundNames.insert(s.name2);
        }
        if (s.kind == StmtKind::Destructure)
            for (const auto& name : s.names) boundNames.insert(name);
        if (s.kind == StmtKind::Try && !s.catchName.empty()) boundNames.insert(s.catchName);
        if (s.expr) scanExpr(*s.expr, inClosure);
        if (s.expr2) scanExpr(*s.expr2, inClosure);
        if (s.target) scanExpr(*s.target, inClosure);
        scanStmts(s.body, inClosure);
        scanStmts(s.elseBody, inClosure);
        scanStmts(s.finallyBody, inClosure);
    };
    scanStmts = [&](const std::vector<StmtPtr>& stmts, bool inClosure) {
        for (const auto& s : stmts) scanStmt(*s, inClosure);
    };
    /* Conservative program-wide collection: a binding, closure mention, or
       extension receiver anywhere in the program disqualifies the name here,
       which also keeps slotted globals from going stale. */
    for (const auto& f : program_.funcs) scanStmts(f.body, false);
    bool programHasGlobals = false;
    for (const auto& f : program_.funcs)
        if (containsDynamicGlobalsInStmts(f.body)) programHasGlobals = true;

    auto slottableName = [&](const std::string& name) {
        return !forbiddenNames.count(name) && !boundNames.count(name) &&
               !closureNames.count(name) && !refNames.count(name) &&
               !nativeIntVars_.count(name) && !guardedIntVars_.count(name) &&
               !stringBuilderVars_.count(name) && !nativeValueVars_.count(name);
    };

    /* Parameters. Default expressions can observe earlier parameters via the
       environment, so retain their cells rather than optimizing them away. */
    if (!hasDefaults(fn)) {
        std::set<std::string> seen;
        bool duplicate = false;
        for (const auto& param : fn.params)
            if (!seen.insert(param.name).second) duplicate = true;
        if (!duplicate) {
            for (const auto& param : fn.params) {
                if (param.byReference || param.isConst || isIntAnn(param.typeAnn)) continue;
                if (slottableName(param.name)) paramSlotVars_.insert(param.name);
            }
            /* A slotted parameter that is never assigned in this body needs
               no environment cell at all: every read goes through the slot,
               closures/globals/spawn-callees were excluded above (spawn
               callees now load the slot too), and the argument value is
               rooted for the frame by an explicit borrowed-own registration
               at entry. Assigned parameters keep their cell exactly as
               before, so writes from nested blocks keep finding it. */
            std::set<std::string> assignedNames;
            std::function<void(const Expr&)> findAssignExpr;
            std::function<void(const Stmt&)> findAssignStmt;
            findAssignExpr = [&](const Expr& e) {
                if (e.a) findAssignExpr(*e.a);
                if (e.b) findAssignExpr(*e.b);
                for (const auto& arg : e.args) if (arg) findAssignExpr(*arg);
                for (const auto& part : e.strParts) if (part.expr) findAssignExpr(*part.expr);
                for (const auto& clause : e.comprehension) {
                    if (clause.iterable) findAssignExpr(*clause.iterable);
                    for (const auto& filter : clause.filters) if (filter) findAssignExpr(*filter);
                }
                if (e.function) for (const auto& s : e.function->body) findAssignStmt(*s);
            };
            findAssignStmt = [&](const Stmt& s) {
                if ((s.kind == StmtKind::Assign || s.kind == StmtKind::CompoundAssign) &&
                    s.target && s.target->kind == ExprKind::Ident)
                    assignedNames.insert(s.target->name);
                if (s.kind == StmtKind::For) {
                    assignedNames.insert(s.name);
                    if (!s.name2.empty()) assignedNames.insert(s.name2);
                }
                if (s.kind == StmtKind::Destructure)
                    for (const auto& name : s.names) assignedNames.insert(name);
                if (s.expr) findAssignExpr(*s.expr);
                if (s.expr2) findAssignExpr(*s.expr2);
                if (s.target) findAssignExpr(*s.target);
                for (const auto& sub : s.body) findAssignStmt(*sub);
                for (const auto& sub : s.elseBody) findAssignStmt(*sub);
                for (const auto& sub : s.finallyBody) findAssignStmt(*sub);
            };
            for (const auto& s : fn.body) findAssignStmt(*s);
            for (const auto& name : paramSlotVars_)
                if (!assignedNames.count(name)) paramNoEnvVars_.insert(name);
        }
    }

    /* Reads/writes of one name, for loop-local eligibility. A direct Ident
       assignment target is a write; a compound target is a read as well. */
    std::function<bool(const Expr&, const std::string&)> exprReads;
    std::function<bool(const Stmt&, const std::string&, const Stmt*)> stmtReads;
    exprReads = [&](const Expr& e, const std::string& name) -> bool {
        if (e.kind == ExprKind::Ident) return e.name == name;
        if (e.kind == ExprKind::Call && !e.a && e.name == name) return true;
        if (e.a && exprReads(*e.a, name)) return true;
        if (e.b && exprReads(*e.b, name)) return true;
        for (const auto& arg : e.args) if (arg && exprReads(*arg, name)) return true;
        for (const auto& part : e.strParts) if (part.expr && exprReads(*part.expr, name)) return true;
        for (const auto& clause : e.comprehension) {
            if (clause.iterable && exprReads(*clause.iterable, name)) return true;
            for (const auto& filter : clause.filters) if (filter && exprReads(*filter, name)) return true;
        }
        if (e.function)
            for (const auto& s : e.function->body) if (stmtReads(*s, name, nullptr)) return true;
        return false;
    };
    stmtReads = [&](const Stmt& s, const std::string& name, const Stmt* skip) -> bool {
        if (&s == skip) return false;
        if (s.expr && exprReads(*s.expr, name)) return true;
        if (s.expr2 && exprReads(*s.expr2, name)) return true;
        if (s.target) {
            if (s.target->kind == ExprKind::Ident) {
                if (s.kind == StmtKind::CompoundAssign && s.target->name == name) return true;
            } else if (exprReads(*s.target, name)) return true;
        }
        for (const auto& sub : s.body) if (stmtReads(*sub, name, skip)) return true;
        for (const auto& sub : s.elseBody) if (stmtReads(*sub, name, skip)) return true;
        for (const auto& sub : s.finallyBody) if (stmtReads(*sub, name, skip)) return true;
        return false;
    };
    auto countWrites = [&](const std::string& name) {
        int writes = 0;
        std::function<void(const Expr&)> inExpr;
        std::function<void(const Stmt&)> inStmt;
        inExpr = [&](const Expr& e) {
            if (e.a) inExpr(*e.a);
            if (e.b) inExpr(*e.b);
            for (const auto& arg : e.args) if (arg) inExpr(*arg);
            for (const auto& part : e.strParts) if (part.expr) inExpr(*part.expr);
            for (const auto& clause : e.comprehension) {
                if (clause.iterable) inExpr(*clause.iterable);
                for (const auto& filter : clause.filters) if (filter) inExpr(*filter);
            }
            if (e.function) for (const auto& s : e.function->body) inStmt(*s);
        };
        inStmt = [&](const Stmt& s) {
            if ((s.kind == StmtKind::Assign || s.kind == StmtKind::CompoundAssign) &&
                s.target && s.target->kind == ExprKind::Ident && s.target->name == name) writes++;
            if (s.expr) inExpr(*s.expr);
            if (s.expr2) inExpr(*s.expr2);
            if (s.target) inExpr(*s.target);
            for (const auto& sub : s.body) inStmt(*sub);
            for (const auto& sub : s.elseBody) inStmt(*sub);
            for (const auto& sub : s.finallyBody) inStmt(*sub);
        };
        for (const auto& f : program_.funcs)
            for (const auto& s : f.body) inStmt(*s);
        return writes;
    };

    /* Direct loop-body locals (while and for). */
    std::vector<const Stmt*> loops;
    {
        std::function<void(const std::vector<StmtPtr>&)> walk = [&](const std::vector<StmtPtr>& stmts) {
            for (const auto& s : stmts) {
                if (s->kind == StmtKind::While || s->kind == StmtKind::For) loops.push_back(s.get());
                walk(s->body); walk(s->elseBody); walk(s->finallyBody);
            }
        };
        walk(fn.body);
    }
    for (const Stmt* w : loops) {
        if (programHasGlobals) break;
        for (size_t idx = 0; idx < w->body.size(); ++idx) {
            const Stmt& assign = *w->body[idx];
            if (assign.kind != StmtKind::Assign || !assign.target ||
                assign.target->kind != ExprKind::Ident) continue;
            const std::string& name = assign.target->name;
            if (paramNames.count(name) || !slottableName(name)) continue;
            if (countWrites(name) != 1) continue;
            if ((w->expr && exprReads(*w->expr, name)) || (w->expr2 && exprReads(*w->expr2, name))) continue;
            bool bad = false;
            for (size_t i = 0; i <= idx && !bad; ++i)
                if (stmtReads(*w->body[i], name, nullptr)) bad = true;
            for (const auto& s : w->elseBody)
                if (stmtReads(*s, name, nullptr)) bad = true;
            for (const auto& s : fn.body)
                if (stmtReads(*s, name, w)) bad = true;
            if (bad) continue;
            loopSlotVars_.insert(name);
            {
                std::function<bool(const Stmt&)> hasTry = [&](const Stmt& st) {
                    if (st.kind == StmtKind::Try) return true;
                    for (const auto& sub : st.body) if (hasTry(*sub)) return true;
                    for (const auto& sub : st.elseBody) if (hasTry(*sub)) return true;
                    for (const auto& sub : st.finallyBody) if (hasTry(*sub)) return true;
                    return false;
                };
                bool anyTry = false;
                for (const auto& sub : w->body) if (hasTry(*sub)) { anyTry = true; break; }
                const Expr* rhs = assign.expr.get();
                while (rhs && rhs->kind == ExprKind::Paren) rhs = rhs->a.get();
                /* String literal construction is fresh and unregistered; keep
                   its environment ownership unless another owner is proven. */
                if (!anyTry && rhs && rhs->kind != ExprKind::StringLit) loopSlotBareVars_.insert(name);
            }
        }
    }

    /* Root-assigned locals: assigned exactly once program-wide by a direct
       top-level statement of this function, and never read before that
       statement executes. The slot then mirrors the (single) environment
       cell for the rest of the frame — program-wide write uniqueness and
       the absence of dynamic globals keep it from going stale. */
    if (!programHasGlobals) {
        for (size_t idx = 0; idx < fn.body.size(); ++idx) {
            const Stmt& assign = *fn.body[idx];
            if (assign.kind != StmtKind::Assign || !assign.target ||
                assign.target->kind != ExprKind::Ident) continue;
            const std::string& name = assign.target->name;
            if (paramNames.count(name) || !slottableName(name)) continue;
            if (countWrites(name) != 1) continue;
            bool bad = false;
            for (size_t i = 0; i <= idx && !bad; ++i)
                if (stmtReads(*fn.body[i], name, nullptr)) bad = true;
            if (!bad) rootSlotVars_.insert(name);
        }
    }

    /* Frameless functions: no frame environment is allocated when every
       binding in the body is already slotted or native-integer, every
       parameter is cell-free or native-integer, and nothing can observe
       the frame environment (no function literals, no try arms, no
       dynamic globals, no root-slot writes that would land in the wrong
       environment). Reads then resolve through the captured environment
       exactly as they would through an empty frame. */
    if (!(program_.scriptMode && fn.name == "main") && rootSlotVars_.empty()) {
        bool hasLit = false, hasTry = false;
        std::set<std::string> bindings;
        std::function<void(const Expr&)> walkExpr;
        std::function<void(const Stmt&)> walkStmt;
        walkExpr = [&](const Expr& e) {
            if (e.function) { hasLit = true; return; }
            if (e.a) walkExpr(*e.a);
            if (e.b) walkExpr(*e.b);
            for (const auto& arg : e.args) if (arg) walkExpr(*arg);
            for (const auto& part : e.strParts) if (part.expr) walkExpr(*part.expr);
            for (const auto& clause : e.comprehension) {
                if (clause.iterable) walkExpr(*clause.iterable);
                for (const auto& filter : clause.filters) if (filter) walkExpr(*filter);
            }
        };
        walkStmt = [&](const Stmt& s) {
            if (s.kind == StmtKind::Try) hasTry = true;
            if ((s.kind == StmtKind::Assign || s.kind == StmtKind::CompoundAssign) &&
                s.target && s.target->kind == ExprKind::Ident)
                bindings.insert(s.target->name);
            if (s.kind == StmtKind::For) {
                bindings.insert(s.name);
                if (!s.name2.empty()) bindings.insert(s.name2);
            }
            if (s.kind == StmtKind::Destructure)
                for (const auto& name : s.names) bindings.insert(name);
            if (s.kind == StmtKind::Try && !s.catchName.empty()) bindings.insert(s.catchName);
            if (s.expr) walkExpr(*s.expr);
            if (s.expr2) walkExpr(*s.expr2);
            if (s.target) walkExpr(*s.target);
            for (const auto& sub : s.body) walkStmt(*sub);
            for (const auto& sub : s.elseBody) walkStmt(*sub);
            for (const auto& sub : s.finallyBody) walkStmt(*sub);
        };
        for (const auto& s : fn.body) walkStmt(*s);
        bool paramsOk = true;
        for (const auto& param : fn.params)
            if (!paramNoEnvVars_.count(param.name) && !nativeIntVars_.count(param.name)) paramsOk = false;
        bool bindingsOk = true;
        for (const auto& name : bindings)
            if (!nativeIntVars_.count(name) && !loopSlotVars_.count(name) &&
                !paramNoEnvVars_.count(name)) bindingsOk = false;
        frameless_ = !hasLit && !hasTry && paramsOk && bindingsOk;
    }
}

/* ---------- fast for-loops ----------
   A single-target for-loop whose variable is never observed outside the body
   can keep its value in a guarded native slot: integer lists are read
   unboxed (with a per-iteration storageKind/bounds guard falling back to the
   boxed bind path), numeric-for values are always ints, and the iteration
   environment never needs a wipe because the body cannot introduce new
   environment entries. */

/* True when executing the statement may push a resource (value, env, cell,
   or string builder) onto the runtime resource stack and therefore needs an
   enclosing mark to release it. Purely arithmetic/branching statements over
   existing variables do not, so their loops can skip the per-iteration mark. */
bool DynamicCodegen::stmtMayAllocate(const Stmt& s) {
    /* When an assignment is lowered wholly into an unboxed integer slot,
       even an inlined user-function call in its RHS creates no runtime value
       or resource-stack entry. Do not emit a mark/pop around that loop body. */
    if ((s.kind == StmtKind::Assign || s.kind == StmtKind::CompoundAssign) && s.target &&
        s.target->kind == ExprKind::Ident && nativeIntVars_.count(s.target->name) && s.expr &&
        isNativeIntExpr(*s.expr)) return false;
    /* Guarded integer-list operations on a slot-loaded list register no
       resource-stack entry on either path: the inline path touches only
       the packed buffer, and the fallbacks (p_list_push_int /
       p_index_set_int) allocate only unregistered storage owned by the
       list. A slot load (unlike p_env_get) also registers nothing. */
    auto slotLoadedList = [&](const Expr* e) {
        return e && e->kind == ExprKind::Ident && nativeValueSlots_.count(e->name);
    };
    if (s.kind == StmtKind::ExprStmt && s.expr && s.expr->kind == ExprKind::Call &&
        s.expr->name == "push" && !s.expr->a && stableBuiltins_.count("push") &&
        !inlineIntShadowedNames_.count("push") && s.expr->args.size() == 2 &&
        slotLoadedList(s.expr->args[0].get()) && isNativeIntExpr(*s.expr->args[1]))
        return false;
    if (s.kind == StmtKind::Assign && s.target && s.target->kind == ExprKind::Index &&
        slotLoadedList(s.target->a.get()) && s.target->b && isNativeIntExpr(*s.target->b) &&
        s.expr && isNativeIntExpr(*s.expr))
        return false;
    /* Boolean stores into a literal list also avoid resource registration:
       the packed path writes in place and the generic list fallback owns its
       storage. The literal-list fact rules out maps, strings and arbitrary
       objects whose fallback may register temporaries. */
    if (s.kind == StmtKind::Assign && s.target && s.target->kind == ExprKind::Index &&
        s.target->a && s.target->a->kind == ExprKind::Ident && nativeValueVars_.count(s.target->a->name) &&
        !nativeMapVars_.count(s.target->a->name) && s.target->b && isNativeIntExpr(*s.target->b) &&
        s.expr && s.expr->kind == ExprKind::BoolLit)
        return false;
    bool alloc = false;
    std::function<void(const Expr&)> scanExpr = [&](const Expr& e) {
        if (alloc) return;
        switch (e.kind) {
            case ExprKind::IntLit: case ExprKind::FloatLit: case ExprKind::BoolLit:
            case ExprKind::NilLit:
                return;
            case ExprKind::Ident:
                /* In a frameless body an identifier read is a slot load and
                   registers nothing. In an env-framed body it lowers to
                   p_env_get, whose owned result is pushed on the resource
                   stack: without a per-iteration mark/pop the stack grows
                   by one entry per read per iteration, and every GC cycle
                   rescans it whole (quadratic loop times). Native-int
                   assignments never reach here (early return above). */
                if (!frameless_ && !nativeValueSlots_.count(e.name) && !nativeIntVars_.count(e.name) &&
                    !nativeIntBindings_.count(e.name)) alloc = true;
                return;
            case ExprKind::StringLit:
                if (e.strParts.empty()) return; /* literal string is immortal */
                alloc = true; return;
            case ExprKind::Call: case ExprKind::FunctionLit: case ExprKind::ArrayLit:
            case ExprKind::ListComp: case ExprKind::DictComp: case ExprKind::MapLit:
            case ExprKind::Range:
                alloc = true; return;
            default: break;
        }
        if (e.a) scanExpr(*e.a);
        if (e.b) scanExpr(*e.b);
        for (const auto& arg : e.args) scanExpr(*arg);
        for (const auto& clause : e.comprehension) {
            if (clause.iterable) scanExpr(*clause.iterable);
            for (const auto& filter : clause.filters) if (filter) scanExpr(*filter);
        }
        for (const auto& part : e.strParts) if (part.expr) scanExpr(*part.expr);
    };
    if (s.kind == StmtKind::Break || s.kind == StmtKind::Continue || s.kind == StmtKind::Return) {
        if (s.expr) scanExpr(*s.expr);
        return alloc;
    }
    if (s.kind == StmtKind::Try) return true;
    if (s.expr) scanExpr(*s.expr);
    if (s.expr2) scanExpr(*s.expr2);
    if (s.target) scanExpr(*s.target);
    if (s.kind == StmtKind::For || s.kind == StmtKind::While || s.kind == StmtKind::If || s.kind == StmtKind::Block)
        return true; /* nested control flow: keep it simple */
    return alloc;
}
bool DynamicCodegen::loopBodyMayAllocate(const std::vector<StmtPtr>& body) {
    for (const auto& st : body) if (stmtMayAllocate(*st)) return true;
    return false;
}

bool DynamicCodegen::loopVarObservedElsewhere(const FuncDef& fn, const Stmt& loop, const std::string& name) {
    std::function<bool(const Expr&)> exprHits = [&](const Expr& e) -> bool {
        if (e.kind == ExprKind::Ident && e.name == name) return true;
        if (e.kind == ExprKind::Call && e.name == name) return true;
        if (e.kind == ExprKind::FunctionLit) return false; /* closures cannot reach this loop's child env */
        for (const auto& c : e.comprehension)
            for (const auto& t : c.targets) if (t == name) return true;
        if (e.a && exprHits(*e.a)) return true;
        if (e.b && exprHits(*e.b)) return true;
        for (const auto& a : e.args) if (a && exprHits(*a)) return true;
        for (const auto& p : e.strParts) if (p.expr && exprHits(*p.expr)) return true;
        for (const auto& c : e.comprehension) {
            if (c.iterable && exprHits(*c.iterable)) return true;
            for (const auto& f : c.filters) if (f && exprHits(*f)) return true;
        }
        return false;
    };
    std::function<bool(const std::vector<StmtPtr>&)> walk = [&](const std::vector<StmtPtr>& stmts) -> bool {
        for (const auto& sp : stmts) {
            const Stmt& s = *sp;
            if (&s == &loop) { /* the loop's own header, but never its body */
                if (s.expr && exprHits(*s.expr)) return true;
                if (s.expr2 && exprHits(*s.expr2)) return true;
                continue;
            }
            if (s.kind == StmtKind::Destructure)
                for (const auto& n : s.names) if (n == name) return true;
            if (s.kind == StmtKind::For && (s.name == name || s.name2 == name)) {
                if (s.name2 == name || s.name2.size()) return true;
                if (s.expr && exprHits(*s.expr)) return true;
                if (s.expr2 && exprHits(*s.expr2)) return true;
                if (walk(s.elseBody) || walk(s.finallyBody)) return true;
                continue; /* a separate single-target loop owns its own binding */
            }
            if (s.expr && exprHits(*s.expr)) return true;
            if (s.expr2 && exprHits(*s.expr2)) return true;
            if (s.target && exprHits(*s.target)) return true;
            if (walk(s.body)) return true;
            if (walk(s.elseBody)) return true;
            if (walk(s.finallyBody)) return true;
        }
        return false;
    };
    if (walk(fn.body)) return true;
    for (const auto& other : program_.funcs)
        if (&other != &fn && walk(other.body)) return true;
    return false;
}

bool DynamicCodegen::spawnArgUsesName(const std::vector<StmtPtr>& body, const std::string& name) {
    std::function<bool(const Expr&)> ex = [&](const Expr& e) -> bool {
        if (e.kind == ExprKind::Unary && (e.op == "spawn" || e.op == "parallel") && e.a && e.a->kind == ExprKind::Call)
            for (const auto& a : e.a->args)
                if (a && a->kind == ExprKind::Ident && a->name == name) return true;
        if (e.kind == ExprKind::FunctionLit && e.function) {
            std::function<bool(const std::vector<StmtPtr>&)> st = [&](const std::vector<StmtPtr>& stmts) -> bool {
                for (const auto& sp : stmts) {
                    if (sp->expr && ex(*sp->expr)) return true;
                    if (sp->expr2 && ex(*sp->expr2)) return true;
                    if (sp->target && ex(*sp->target)) return true;
                    if (st(sp->body) || st(sp->elseBody) || st(sp->finallyBody)) return true;
                }
                return false;
            };
            if (st(e.function->body)) return true;
        }
        if (e.a && ex(*e.a)) return true;
        if (e.b && ex(*e.b)) return true;
        for (const auto& a : e.args) if (a && ex(*a)) return true;
        for (const auto& p : e.strParts) if (p.expr && ex(*p.expr)) return true;
        for (const auto& c : e.comprehension) {
            if (c.iterable && ex(*c.iterable)) return true;
            for (const auto& f : c.filters) if (f && ex(*f)) return true;
        }
        return false;
    };
    std::function<bool(const std::vector<StmtPtr>&)> st = [&](const std::vector<StmtPtr>& stmts) -> bool {
        for (const auto& sp : stmts) {
            if (sp->expr && ex(*sp->expr)) return true;
            if (sp->expr2 && ex(*sp->expr2)) return true;
            if (sp->target && ex(*sp->target)) return true;
            if (st(sp->body) || st(sp->elseBody) || st(sp->finallyBody)) return true;
        }
        return false;
    };
    return st(body);
}

bool DynamicCodegen::loopBodyEnvSafe(const std::vector<StmtPtr>& body, const std::set<std::string>& boundBefore) {
    for (const auto& sp : body) {
        const Stmt& s = *sp;
        if (s.kind == StmtKind::Try) return false;
        if (s.kind == StmtKind::Assign || s.kind == StmtKind::CompoundAssign) {
            if (s.target && s.target->kind == ExprKind::Ident && !boundBefore.count(s.target->name)) return false;
        } else if (s.kind == StmtKind::Destructure) {
            for (const auto& n : s.names) if (n != "_" && !boundBefore.count(n)) return false;
        } else if (s.kind == StmtKind::For) {
            continue; /* nested loops always get their own child environment */
        }
        /* If/While/Block may share this environment, so descend
           conservatively even when they might create their own child. */
        if (!loopBodyEnvSafe(s.body, boundBefore)) return false;
        if (!loopBodyEnvSafe(s.elseBody, boundBefore)) return false;
        if (!loopBodyEnvSafe(s.finallyBody, boundBefore)) return false;
    }
    return true;
}

bool DynamicCodegen::fastForEligible(const FuncDef& fn, const Stmt& loop) {
    if (loop.name.empty() || loop.name == "_" || !loop.name2.empty()) return false;
    if (!loopBindingSafe(loop)) return false;
    if (hasConcurrency_) return false; /* concurrent mutation could break unboxed reads */
    if (nativeIntVars_.count(loop.name) || guardedIntVars_.count(loop.name) ||
        nativeValueVars_.count(loop.name) || stringBuilderVars_.count(loop.name)) return false;
    if (knownEnvironmentNames_.count(loop.name)) return false;
    for (const auto& p : fn.params) if (p.name == loop.name) return false;
    if (!canReuseIterationEnvironment(loop.body, loop.name, "")) return false;
    if (loopVarObservedElsewhere(fn, loop, loop.name)) return false;
    if (spawnArgUsesName(loop.body, loop.name)) return false;
    std::set<std::string> bound = knownEnvironmentNames_;
    for (const auto& name : nativeIntVars_) bound.insert(name);
    for (const auto& name : guardedIntVars_) bound.insert(name);
    for (const auto& name : nativeValueVars_) bound.insert(name);
    for (const auto& name : stringBuilderVars_) bound.insert(name);
    for (const auto& name : loopSlotVars_) bound.insert(name);
    int topIdx = -1;
    for (size_t i = 0; i < fn.body.size(); i++)
        if (stmtTreeContains(*fn.body[i], &loop)) { topIdx = (int)i; break; }
    if (topIdx < 0) return false;
    for (int i = 0; i < topIdx; i++) {
        const Stmt& s = *fn.body[i];
        if ((s.kind == StmtKind::Assign || s.kind == StmtKind::CompoundAssign) &&
            s.target && s.target->kind == ExprKind::Ident) bound.insert(s.target->name);
    }
    bound.insert(loop.name);
    return loopBodyEnvSafe(loop.body, bound);
}

/* Loop-invariant guard hoisting for guarded compound assignments. When the
   loop body cannot call anything, mutate containers, or reassign the
   compound's sources, the guard (target still int / right-hand side still
   int / nonzero divisor) is evaluated once before the loop and the body runs
   a raw unboxed fast path behind a single predictable branch. */
void DynamicCodegen::emitHoistedGuards(const std::vector<StmtPtr>& body, const std::string& loopVar, bool numericLoop, bool eligible, const std::string& env) {
    if (hasConcurrency_) return;
    std::function<bool(const Expr&)> ex = [&](const Expr& e) -> bool {
        if (e.kind == ExprKind::Call) return true;
        if (e.kind == ExprKind::Unary && (e.op == "spawn" || e.op == "parallel")) return true;
        if (e.kind == ExprKind::ListComp || e.kind == ExprKind::DictComp) return true;
        if (e.kind == ExprKind::FunctionLit) return false; /* creation is pure; bodies cannot run without calls */
        if (e.a && ex(*e.a)) return true;
        if (e.b && ex(*e.b)) return true;
        for (const auto& a : e.args) if (a && ex(*a)) return true;
        for (const auto& p : e.strParts) if (p.expr && ex(*p.expr)) return true;
        for (const auto& c : e.comprehension) {
            if (c.iterable && ex(*c.iterable)) return true;
            for (const auto& f : c.filters) if (f && ex(*f)) return true;
        }
        return false;
    };
    std::function<bool(const std::vector<StmtPtr>&)> impure = [&](const std::vector<StmtPtr>& stmts) -> bool {
        for (const auto& sp : stmts) {
            const Stmt& st = *sp;
            if (st.kind == StmtKind::Try) return true;
            if (st.kind == StmtKind::Destructure) return true;
            if (st.target && (st.target->kind == ExprKind::Field || st.target->kind == ExprKind::Index)) return true;
            if ((st.expr && ex(*st.expr)) || (st.expr2 && ex(*st.expr2)) || (st.target && ex(*st.target))) return true;
            if (impure(st.body) || impure(st.elseBody)) return true;
        }
        return false;
    };
    if (impure(body)) return;

    std::vector<const Stmt*> candidates;
    std::function<void(const std::vector<StmtPtr>&)> find = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& sp : stmts) {
            if (sp->kind == StmtKind::CompoundAssign && sp->target && sp->target->kind == ExprKind::Ident &&
                guardedIntVars_.count(sp->target->name))
                candidates.push_back(sp.get());
            find(sp->body);
            find(sp->elseBody);
        }
    };
    find(body);
    if (candidates.empty()) return;

    std::function<void(const Expr&, std::set<std::string>&)> freeIdents = [&](const Expr& e, std::set<std::string>& out) {
        if (e.kind == ExprKind::Ident) { out.insert(e.name); return; }
        if (e.kind == ExprKind::FunctionLit) return;
        if (e.a) freeIdents(*e.a, out);
        if (e.b) freeIdents(*e.b, out);
        for (const auto& a : e.args) if (a) freeIdents(*a, out);
        for (const auto& p : e.strParts) if (p.expr) freeIdents(*p.expr, out);
        for (const auto& c : e.comprehension) {
            if (c.iterable) freeIdents(*c.iterable, out);
            for (const auto& f : c.filters) if (f) freeIdents(*f, out);
        }
    };

    for (const Stmt* cand : candidates) {
        const std::string& target = cand->target->name;
        std::set<std::string> sources;
        freeIdents(*cand->expr, sources);
        bool usesLoopVar = !loopVar.empty() && sources.count(loopVar) != 0;
        if (usesLoopVar && !eligible) continue;
        if (usesLoopVar && sources.size() != 1) continue; /* only a bare loop-variable right-hand side */
        /* No other statement in the body may touch the sources or the target. */
        bool bad = false;
        std::function<bool(const std::vector<StmtPtr>&)> scan = [&](const std::vector<StmtPtr>& stmts) -> bool {
            for (const auto& sp : stmts) {
                if (sp.get() == cand) continue;
                if (sp->target && sp->target->kind == ExprKind::Ident) {
                    const std::string& n = sp->target->name;
                    if (n == target || sources.count(n)) return true;
                }
                if (sp->kind == StmtKind::Destructure)
                    for (const auto& n : sp->names) if (n == target || sources.count(n)) return true;
                if (scan(sp->body) || scan(sp->elseBody)) return true;
            }
            return false;
        };
        bad = scan(body);
        if (bad) continue;
        if (usesLoopVar) {
            const Expr* rhs = cand->expr.get();
            while (rhs && rhs->kind == ExprKind::Paren) rhs = rhs->a.get();
            if (!rhs || rhs->kind != ExprKind::Ident || rhs->name != loopVar) continue;
        }
        HoistedGuard hg;
        std::string ok = temp();
        emit(ok + " =l loadl " + guardedIntFlags_.at(target));
        if (usesLoopVar) {
            hg.usesLoopVar = true;
            hg.loopVar = loopVar;
            if (!numericLoop && !fastOkTemp_.empty()) {
                std::string combined = temp();
                emit(combined + " =l and " + ok + ", " + fastOkTemp_);
                ok = combined;
            }
        } else {
            std::string v = expr(*cand->expr, env);
            std::string isInt = temp(), combined = temp();
            emit(isInt + " =l call $p_is_int(l " + v + ")");
            emit(combined + " =l and " + ok + ", " + isInt);
            ok = combined;
            if (cand->op == "%=") {
                std::string raw = temp(), nz = temp(), c2 = temp();
                emit(raw + " =l call $p_as_int(l " + v + ")");
                emit(nz + " =l cnel " + raw + ", 0");
                emit(c2 + " =l and " + ok + ", " + nz);
                ok = c2;
            }
            hg.rhsPre = v;
        }
        hg.ok = ok;
        hoistedGuards_[cand] = hg;
    }
}

void DynamicCodegen::discoverFastForLoops(const FuncDef& fn) {
    fastForStmts_.clear();
    if (hasConcurrency_) return;
    std::vector<const Stmt*> singleFors;
    std::function<void(const std::vector<StmtPtr>&)> collect = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& sp : stmts) {
            if (sp->kind == StmtKind::For && sp->name2.empty() && !sp->name.empty() && sp->name != "_")
                singleFors.push_back(sp.get());
            collect(sp->body);
            collect(sp->elseBody);
            collect(sp->finallyBody);
        }
    };
    collect(fn.body);
    std::set<std::string> ineligibleNames;
    std::vector<const Stmt*> eligible;
    for (const Stmt* loop : singleFors) {
        bool nested = false;
        for (const Stmt* other : singleFors) {
            if (other == loop || other->name != loop->name) continue;
            if (stmtTreeContains(*loop, other) || stmtTreeContains(*other, loop)) { nested = true; break; }
        }
        if (nested || !fastForEligible(fn, *loop)) ineligibleNames.insert(loop->name);
        else eligible.push_back(loop);
    }
    /* The guarded slot/flag is per name in this function. Disjoint loops may
       share it, but only when every same-name loop is safe; otherwise an
       unsafe loop could write the environment while another loop's slot is
       still active. */
    for (const Stmt* loop : eligible) {
        if (ineligibleNames.count(loop->name)) continue;
        guardedIntVars_.insert(loop->name);
        fastForStmts_.insert(loop);
    }
}

void DynamicCodegen::releaseStringBuilders() {
    /* String-builder handles live for one function invocation; free them on
       every exit path (creating the builder happened inside a statement scope
       that has already been popped). */
    for (const auto& name : stringBuilderVars_) {
        auto slot = stringBuilderSlots_.find(name);
        if (slot == stringBuilderSlots_.end()) continue;
        std::string handle = temp();
        emit(handle + " =l loadl " + slot->second);
        std::string zero = temp();
        emit(zero + " =l copy 0");
        emit("storel " + zero + ", " + slot->second);
        emit("call $p_string_builder_free(l " + handle + ")");
    }
}

/* Match `type(x) == "lit"` / `!=` (either operand order) under a stable,
   unshadowed `type` builtin. On a match, `call` is the type() call and
   `lit` the literal-string operand. */
bool DynamicCodegen::matchTypeTest(const Expr& e, const Expr*& call, const Expr*& lit) const {
    call = nullptr; lit = nullptr;
    if (e.kind != ExprKind::Binary || (e.op != "==" && e.op != "!=")) return false;
    if (!stableBuiltins_.count("type") || inlineIntShadowedNames_.count("type")) return false;
    auto isTypeCall = [](const Expr* x) {
        return x && x->kind == ExprKind::Call && x->name == "type" && !x->a && x->args.size() == 1;
    };
    auto isLit = [](const Expr* x) {
        return x && x->kind == ExprKind::StringLit && x->strParts.size() == 1 && !x->strParts[0].expr;
    };
    if (isTypeCall(e.a.get()) && isLit(e.b.get())) { call = e.a.get(); lit = e.b.get(); return true; }
    if (isTypeCall(e.b.get()) && isLit(e.a.get())) { call = e.b.get(); lit = e.a.get(); return true; }
    return false;
}

/* Emit a type() test directly as a raw 0/1 truth value (no boxed bool, no
   p_truthy call). Returns false when the expression is not a type test. */
bool DynamicCodegen::emitTypeTestTruth(const Expr& e, const std::string& env, std::string& truth) {
    const Expr* call = nullptr; const Expr* lit = nullptr;
    if (!matchTypeTest(e, call, lit)) return false;
    std::string value = expr(*call->args[0], env), raw = temp();
    emit(raw + " =w call $p_type_matches(l " + value + ", l " + dataString(lit->strParts[0].text) + ")");
    if (e.op == "!=") {
        std::string inv = temp();
        emit(inv + " =w ceqw " + raw + ", 0");
        raw = inv;
    }
    truth = temp();
    emit(truth + " =l extuw " + raw);
    return true;
}

void DynamicCodegen::emitTypeCheck(const std::string& value, const std::string& descriptor) {
    if (descriptor.empty()) return;
    emit("call $p_check_type(l " + value + ", l " + dataString(descriptor) + ")");
}

void DynamicCodegen::emitStmtTypeCheck(const Stmt& stmt, const std::string& value) {
    if (stmt.hasEffectiveTypeAnn) emitTypeCheck(value, stmt.effectiveTypeAnn.str());
    else if (stmt.hasTypeAnn) emitTypeCheck(value, stmt.typeAnn.str());
}

std::string DynamicCodegen::referenceIdent(const std::string& name, const std::string& env) {
    /* Owned, registered V_REF pointing at the variable's binding cell. */
    std::string reference = temp();
    emit(reference + " =l call $p_ref(l " + env + ", l " + dataString(name) + ")");
    return reference;
}

bool DynamicCodegen::canReuseIterationEnvironment(const std::vector<StmtPtr>& stmts, const std::string& first, const std::string& second) const {
    std::function<bool(const Expr&)> unsafeExpr = [&](const Expr& expr) {
        if (expr.kind == ExprKind::FunctionLit || containsDynamicGlobals(expr)) return true;
        if (expr.kind == ExprKind::Call && expr.a && expr.a->kind == ExprKind::Field && expr.a->a &&
            expr.a->a->kind == ExprKind::Ident && (expr.a->a->name == first || (!second.empty() && expr.a->a->name == second))) {
            for (const auto& fn : program_.funcs) if (fn.extension && fn.name == expr.a->name) return true;
        }
        if (expr.a && unsafeExpr(*expr.a)) return true;
        if (expr.b && unsafeExpr(*expr.b)) return true;
        for (const auto& arg : expr.args) if (arg && unsafeExpr(*arg)) return true;
        for (const auto& part : expr.strParts) if (part.expr && unsafeExpr(*part.expr)) return true;
        for (const auto& clause : expr.comprehension) {
            if (clause.iterable && unsafeExpr(*clause.iterable)) return true;
            for (const auto& filter : clause.filters) if (filter && unsafeExpr(*filter)) return true;
        }
        return false;
    };
    std::function<bool(const std::vector<StmtPtr>&)> unsafeStmts = [&](const std::vector<StmtPtr>& body) {
        for (const auto& stmt : body) {
            if (stmt->kind == StmtKind::Try) return true;
            if ((stmt->expr && unsafeExpr(*stmt->expr)) || (stmt->expr2 && unsafeExpr(*stmt->expr2)) ||
                (stmt->target && unsafeExpr(*stmt->target)) || unsafeStmts(stmt->body) || unsafeStmts(stmt->elseBody) ||
                unsafeStmts(stmt->finallyBody)) return true;
        }
        return false;
    };
    return !unsafeStmts(stmts);
}

bool DynamicCodegen::needsChildEnvironment(const std::vector<StmtPtr>& stmts) const {
    for (const auto& stmt : stmts) {
        if (stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) {
            if (!stmt->target) return true;
            if (stmt->target->kind == ExprKind::Ident &&
                (nativeIntVars_.count(stmt->target->name) || guardedIntVars_.count(stmt->target->name) ||
                 nativeValueVars_.count(stmt->target->name) || paramSlotVars_.count(stmt->target->name) ||
                 stringBuilderVars_.count(stmt->target->name) ||
                 knownEnvironmentNames_.count(stmt->target->name))) continue;
            if (stmt->target->kind == ExprKind::Field || stmt->target->kind == ExprKind::Index) continue;
            return true;
        }
        if (stmt->kind == StmtKind::Destructure || stmt->kind == StmtKind::For) return true;
    }
    return false;
}

std::string DynamicCodegen::comprehension(const Expr& e, const std::string& env) {
    const bool dictionary = e.kind == ExprKind::DictComp;
    const std::string result = temp();
    emit(result + (dictionary ? " =l call $p_map()" : " =l call $p_list()"));
    std::function<void(size_t, const std::string&)> emitClause;
    /* Each iteration owns a resource-stack mark covering its child environment
       and temporaries; a rejecting filter pops the mark before continuing. */
    emitClause = [&](size_t clauseIndex, const std::string& outerEnv) {
        const ComprehensionClause& clause = e.comprehension[clauseIndex];
        std::string sequence = expr(*clause.iterable, outerEnv);
        { std::string resolved = temp(); emit(resolved + " =l call $p_iter_resolve(l " + sequence + ")"); sequence = resolved; }
        const std::string indexSlot = temp(), zero = temp();
        emit(indexSlot + " =l alloc8 8"); emit(zero + " =l copy 0"); emit("storel " + zero + ", " + indexSlot);
        const std::string condition = label("comp_cond"), body = label("comp_body"),
                           reject = label("comp_reject"), next = label("comp_next"), end = label("comp_end");
        emit("jmp @" + condition); emitLabel(condition);
        const std::string index = temp(), count = temp(), inBounds = temp();
        emit(index + " =l loadl " + indexSlot);
        emit(count + " =l call $p_iter_count(l " + sequence + ")");
        emit(inBounds + " =l csltl " + index + ", " + count);
        emit("jnz " + inBounds + ", @" + body + ", @" + end); emitLabel(body);
        const std::string mark = temp();
        emit(mark + " =l call $p_mark()");
        const std::string child = temp(); emit(child + " =l call $p_env_new(l " + outerEnv + ")");
        if (clause.targets.size() == 1) {
            const std::string value = temp();
            emit(value + " =l call $p_iter_value(l " + sequence + ", l " + index + ")");
            emit("call $p_env_define_static(l " + child + ", l " + dataString(clause.targets[0]) + ", l " + value + ")");
        } else {
            for (size_t target = 0; target < clause.targets.size(); ++target) {
                const std::string value = temp();
                emit(value + " =l call $p_iter_unpack(l " + sequence + ", l " + index + ", l " + std::to_string(target) + ")");
                emit("call $p_env_define_static(l " + child + ", l " + dataString(clause.targets[target]) + ", l " + value + ")");
            }
        }
        for (const auto& filter : clause.filters) {
            const std::string value = expr(*filter, child), truth = temp(), passed = label("comp_filter_pass");
            emit(truth + " =l call $p_truthy(l " + value + ")");
            emit("jnz " + truth + ", @" + passed + ", @" + reject); emitLabel(passed);
        }
        if (clauseIndex + 1 < e.comprehension.size()) {
            emitClause(clauseIndex + 1, child);
        } else if (dictionary) {
            const std::string key = expr(*e.a, child), value = expr(*e.b, child);
            emit("call $p_index_set(l " + result + ", l " + key + ", l " + value + ")");
        } else {
            const std::string value = expr(*e.a, child);
            emit("call $p_list_add(l " + result + ", l " + value + ")");
        }
        emit("call $p_pop(l " + mark + ")");
        emit("jmp @" + next);
        emitLabel(reject);
        emit("call $p_pop(l " + mark + ")");
        emitLabel(next);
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
                    piece = temp(); emit(piece + " =l call $p_literal_string(l " + dataString(part.text) + ")");
                }
                if (first) { combined = piece; first = false; }
                else { std::string joined = temp(); emit(joined + " =l call $p_concat(l " + combined + ", l " + piece + ")"); combined = joined; }
            }
            if (first) { combined = temp(); emit(combined + " =l call $p_literal_string(l " + dataString("") + ")"); }
            emit(out + " =l copy " + combined); return out;
        }
        case ExprKind::Ident: {
            if (auto native = nativeIntBindings_.find(e.name); native != nativeIntBindings_.end()) {
                emit(out + " =l call $p_int(l " + native->second + ")");
            } else if (guardedIntVars_.count(e.name)) {
                const std::string active = temp(), rawLabel = label("guarded_int"), boxedLabel = label("guarded_boxed"), join = label("guarded_join"), slot = temp();
                emit(slot + " =l alloc8 8"); emit(active + " =l loadl " + guardedIntFlags_.at(e.name));
                emit("jnz " + active + ", @" + rawLabel + ", @" + boxedLabel);
                emitLabel(rawLabel);
                std::string raw = temp(), boxed = temp();
                emit(raw + " =l loadl " + nativeIntSlots_.at(e.name)); emit(boxed + " =l call $p_int(l " + raw + ")");
                emit("storel " + boxed + ", " + slot); emit("jmp @" + join);
                emitLabel(boxedLabel);
                std::string value = temp();
                if (auto cached = fastLoopValueSlots_.find(e.name); cached != fastLoopValueSlots_.end())
                    emit(value + " =l loadl " + cached->second);
                else emit(value + " =l call $p_env_get(l " + env + ", l " + dataString(e.name) + ")");
                emit("storel " + value + ", " + slot); emit("jmp @" + join);
                emitLabel(join); emit(out + " =l loadl " + slot);
            } else if (auto builder = stringBuilderSlots_.find(e.name); builder != stringBuilderSlots_.end()) {
                std::string handle = temp(); emit(handle + " =l loadl " + builder->second);
                emit(out + " =l call $p_string_builder_value(l " + handle + ")");
            } else if (auto native = nativeIntSlots_.find(e.name); native != nativeIntSlots_.end()) {
                std::string raw = temp(); emit(raw + " =l loadl " + native->second);
                emit(out + " =l call $p_int(l " + raw + ")");
            } else if (auto value = nativeValueSlots_.find(e.name); value != nativeValueSlots_.end()) {
                emit(out + " =l loadl " + value->second);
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
        case ExprKind::MapLit: {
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
            const std::string target = integerSpecializations_.count(e.function.get())
                ? dispatchName(it->second)
                : fnName(it->second);
            emit(out + " =l call $p_function(l " + target + ", l " + env + ", l " + dataString(referenceFlags(*e.function)) + ", l " + std::to_string(e.function->params.size()) + ", l 0, l " + std::to_string(e.function->isAsync ? 1 : (e.function->isThread ? 2 : 0)) + ")"); emit("call $p_function_signature(l " + out + ", l " + dataString(functionSignature(*e.function)) + ")"); return out;
        }
        case ExprKind::Field: {
            if (e.a && e.a->kind == ExprKind::Ident) {
                auto literalFields = literalMapIntFields_.find(e.a->name);
                if (literalFields != literalMapIntFields_.end()) {
                    auto literalField = literalFields->second.find(e.name);
                    if (literalField != literalFields->second.end()) {
                        emit(out + " =l call $p_int(l " + std::to_string(literalField->second) + ")");
                        return out;
                    }
                }
            }
            std::string obj = expr(*e.a, env);
            emitICRead(out, obj, e.name, true); return out;
        }
        case ExprKind::Index: {
            if (e.a && e.a->kind == ExprKind::Ident && e.b && e.b->kind == ExprKind::IntLit) {
                auto elems = literalListIntValues_.find(e.a->name);
                if (elems != literalListIntValues_.end() && e.b->intVal >= 1 && e.b->intVal <= (long long)elems->second.size()) {
                    emit(out + " =l call $p_int(l " + std::to_string(elems->second[(size_t)e.b->intVal - 1]) + ")");
                    return out;
                }
            }
            if (e.b && e.b->kind == ExprKind::StringLit) {
                std::string key;
                bool constant = true;
                for (const auto& part : e.b->strParts) {
                    if (part.expr) { constant = false; break; }
                    key += part.text;
                }
                if (constant) {
                    std::string obj = expr(*e.a, env);
                    emitICRead(out, obj, key, false);
                    return out;
                }
            }
            if (e.b && isNativeIntExpr(*e.b)) {
                std::string obj = expr(*e.a, env);
                std::string raw = nativeIntExpr(*e.b);
                if (allowUnlockedMapReads_) emitGuardedIntListIndex(out, obj, raw);
                else emit(out + " =l call $p_index_int(l " + obj + ", l " + raw + ")");
                return out;
            }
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
                else if (auto value = nativeValueSlots_.find(call.name); value != nativeValueSlots_.end()) {
                    callee = temp();
                    emit(callee + " =l loadl " + value->second);
                } else {
                    callee = temp();
                    emit(callee + " =l call $p_env_get(l " + env + ", l " + dataString(call.name) + ")");
                }
                std::vector<std::string> args;
                for (const auto& a : call.args) args.push_back(expr(*a, env));
                std::string argv = argVector(args);
                emit(out + " =l call $p_spawn(l " + callee + ", l " + std::to_string(args.size()) + ", l " + argv + ", l " + (e.op == "parallel" ? "1" : "0") + ")");
                return out;
            }
            std::string a = expr(*e.a, env);
            std::string fn = (e.op == "!" || e.op == "not") ? "p_not" : e.op == "-" ? "p_neg" : "p_bit_not";
            emit(out + " =l call $" + fn + "(l " + a + ")"); return out;
        }
        case ExprKind::Binary: {
            // Lower the common type(value) == "name" predicate directly to a
            // tag test. The runtime helper dereferences references and handles nil,
            // preserving type() semantics without constructing/comparing a string.
            if ((e.op == "==" || e.op == "!=") && stableBuiltins_.count("type") &&
                !inlineIntShadowedNames_.count("type")) {
                const Expr* call = nullptr;
                const Expr* lit = nullptr;
                if (e.a && e.a->kind == ExprKind::Call && e.a->name == "type" && !e.a->a && e.a->args.size() == 1 && e.b && e.b->kind == ExprKind::StringLit) { call = e.a.get(); lit = e.b.get(); }
                else if (e.b && e.b->kind == ExprKind::Call && e.b->name == "type" && !e.b->a && e.b->args.size() == 1 && e.a && e.a->kind == ExprKind::StringLit) { call = e.b.get(); lit = e.a.get(); }
                if (call && lit && lit->strParts.size() == 1 && !lit->strParts[0].expr) {
                    std::string value = expr(*call->args[0], env), raw = temp();
                    emit(raw + " =w call $p_type_matches(l " + value + ", l " + dataString(lit->strParts[0].text) + ")");
                    if (e.op == "!=") emit(raw + " =w ceqw " + raw + ", 0");
                    std::string wide = temp(); emit(wide + " =l extuw " + raw);
                    emit(out + " =l call $p_bool(l " + wide + ")");
                    return out;
                }
            }
            if (isNativeIntExpr(e)) {
                std::string raw = nativeIntExpr(e);
                emit(out + " =l call $p_int(l " + raw + ")"); return out;
            }
            // Fast path for `m[k] == nil` / `m[k] != nil` (and reversed): ask the
            // runtime whether the key is absent without materialising the result.
            if (e.op == "==" || e.op == "!=") {
                const Expr *idx = nullptr;
                if (e.a->kind == ExprKind::Index && e.b->kind == ExprKind::NilLit) idx = e.a.get();
                else if (e.b->kind == ExprKind::Index && e.a->kind == ExprKind::NilLit) idx = e.b.get();
                if (idx) {
                    std::string obj = expr(*idx->a, env);
                    std::string key = expr(*idx->b, env);
                    std::string res = temp();
                    emit(res + " =l call $p_index_is_nil(l " + obj + ", l " + key + ")");
                    if (e.op == "!=") emit(res + " =l sub 1, " + res);
                    emit(out + " =l call $p_bool(l " + res + ")");
                    return out;
                }
            }
            if (isNativeBoolExpr(e)) {
                std::string raw = nativeBoolExpr(e, env);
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
            if (e.op == "..") fn = "p_add";
            else if (e.op == "+" || e.op == "-") { emitInlineArith(out, a, b, e.op[0]); return out; }
            else if (e.op == "*" || e.op == "/" || e.op == "%") { emitInlineArith(out, a, b, e.op[0]); return out; }
            else if (e.op == "-") fn = "p_sub";
            else if (e.op == "*") fn = "p_mul";
            else if (e.op == "/") fn = "p_div";
            else if (e.op == "%") fn = "p_mod";
            else if (e.op == "in") fn = "p_contains";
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
            /* Builtin intrinsics: skip the env lookup + p_call when the name
               cannot be shadowed anywhere in the program. Non-list/non-matching
               arguments still fail inside the same runtime function the builtin
               uses, so semantics (including weird calls like push(xs, someFn))
               are unchanged. */
            if (e.name == "push" && !e.a && stableBuiltins_.count("push") &&
                !inlineIntShadowedNames_.count("push") && e.args.size() == 2) {
                std::string list = expr(*e.args[0], env);
                if (isNativeIntExpr(*e.args[1])) {
                    std::string value = nativeIntExpr(*e.args[1]);
                    if (allowUnlockedMapReads_) emitGuardedIntListPush(out, list, value);
                    else emit(out + " =l call $p_list_push_int(l " + list + ", l " + value + ")");
                } else {
                    std::string value = expr(*e.args[1], env);
                    emit("call $p_list_add(l " + list + ", l " + value + ")");
                    emit(out + " =l call $p_nil()");
                }
                return out;
            }
            if (e.name == "len" && !e.a && stableBuiltins_.count("len") && e.args.size() == 1 &&
                e.args[0]->kind == ExprKind::Ident) {
                auto factLen = literalLengths_.find(e.args[0]->name);
                if (factLen != literalLengths_.end()) {
                    emit(out + " =l call $p_int(l " + std::to_string(factLen->second) + ")");
                    return out;
                }
            }
            if (e.name == "len" && !e.a && stableBuiltins_.count("len") && e.args.size() == 1) {
                std::string v = expr(*e.args[0], env), raw = temp();
                emit(raw + " =l call $p_count(l " + v + ")");
                emit(out + " =l call $p_int(l " + raw + ")");
                return out;
            }
            if (e.name == "pop" && !e.a && stableBuiltins_.count("pop") &&
                !inlineIntShadowedNames_.count("pop") && e.args.size() == 1) {
                std::string list = expr(*e.args[0], env);
                emit(out + " =l call $p_list_pop(l " + list + ")");
                return out;
            }
            /* type(v): call the singleton lookup directly — skips env_get and
               the p_call dispatch (type() used to allocate a fresh string). */
            if (e.name == "type" && !e.a && stableBuiltins_.count("type") &&
                !inlineIntShadowedNames_.count("type") && e.args.size() == 1) {
                const Expr& arg = *e.args[0];
                if (isNativeIntExpr(arg)) {
                    /* guaranteed-native integer (never deopts) — no boxing */
                    std::string raw = nativeIntExpr(arg);
                    emit(out + " =l call $p_type_of_int(l " + raw + ")");
                } else {
                    std::string v = expr(arg, env);
                    emit(out + " =l call $p_type_of(l " + v + ")");
                }
                return out;
            }
            if (canInlineIntCall(e)) {
                std::string raw = nativeIntExpr(e);
                emit(out + " =l call $p_int(l " + raw + ")");
                return out;
            }
            if (!e.a && stableDirectFunctions_.count(e.name) && !inlineIntShadowedNames_.count(e.name)) {
                const FuncDef* target = nullptr;
                bool ambiguousTarget = false;
                for (const auto* candidate : functions_) {
                    if (candidate->name != e.name || candidate->extension) continue;
                    if (target) { ambiguousTarget = true; break; }
                    target = candidate;
                }
                if (target && !ambiguousTarget && !target->isAsync && !target->isThread && e.args.size() == target->params.size()) {
                    std::vector<std::string> args;
                    for (const auto& a : e.args) args.push_back(expr(*a, env));
                    std::string argv = argVector(args);
                    const int id = functionIds_.at(target);
                    const std::string fn = integerSpecializations_.count(target)
                        ? dispatchName(id)
                        : fnName(id);
                    emit(out + " =l call " + fn + "(l " + directCallGlobalEnv_ + ", l " + std::to_string(args.size()) + ", l " + argv + ")");
                    return out;
                }
            }
            if (e.a && e.a->kind == ExprKind::Field) {
                const Expr& field = *e.a;
                bool extensionMethod = false;
                for (const auto& fn : program_.funcs) if (fn.extension && fn.name == field.name) { extensionMethod = true; break; }
                const bool nativeMethod = !extensionMethod && (field.name == "add" || field.name == "append" || field.name == "insert" || field.name == "remove" || field.name == "removeAt" || field.name == "copy");
                std::string receiver;
                if (extensionMethod) {
                    if (field.a->kind == ExprKind::Ident) receiver = referenceIdent(field.a->name, env);
                    else { std::string value = expr(*field.a, env); emit((receiver = temp()) + " =l call $p_ref_value(l " + value + ")"); }
                } else receiver = expr(*field.a, env);
                std::vector<std::string> args;
                for (const auto& a : e.args) args.push_back(expr(*a, env));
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
            else if (auto value = nativeValueSlots_.find(e.name); value != nativeValueSlots_.end()) {
                callee = temp(); emit(callee + " =l loadl " + value->second);
            } else {
                callee = temp();
                emit(callee + " =l call $p_env_get(l " + env + ", l " + dataString(e.name) + ")");
            }
            std::vector<std::string> args;
            for (const auto& a : e.args) args.push_back(expr(*a, env));
            std::string argv = argVector(args);
            emit(out + " =l call $p_call(l " + callee + ", l " + std::to_string(args.size()) + ", l " + argv + ")");
            return out;
        }
        default:
            emit(out + " =l call $p_nil()"); return out;
    }
}

void DynamicCodegen::block(const std::vector<StmtPtr>& stmts, const std::string& env) {
    const bool root = blockDepth_++ == 0;
    /* Loop bodies already own a per-iteration mark (popped at the loop back
       edge, on break/continue), so inner statements inside a loop do not
       need their own scopes; skipping them keeps benchmark loops free of
       per-statement runtime calls. */
    const bool perStmtMarks = loops_.empty();
    for (const auto& s : stmts) {
        /* Each statement owns a resource-stack scope: temporaries and frame
           environments created by the statement are released at its end.
           Return/break/continue exit through their own marks. Two shapes
           need no scope of their own: a Return exits through p_exit to the
           function mark (its statement pop is unreachable), and an If with
           a register-free condition (native bool or type test) leaves its
           temporaries to the branch bodies' own per-statement scopes. */
        bool markStmt = perStmtMarks;
        if (markStmt && s->kind == StmtKind::Return) markStmt = false;
        if (markStmt && s->kind == StmtKind::If && s->expr &&
            !needsChildEnvironment(s->body) && !needsChildEnvironment(s->elseBody)) {
            const Expr* call = nullptr; const Expr* lit = nullptr;
            if (isNativeBoolExpr(*s->expr) || matchTypeTest(*s->expr, call, lit)) markStmt = false;
        }
        std::string mark;
        if (markStmt) {
            mark = temp();
            emit(mark + " =l call $p_mark()");
        }
        stmt(*s, env);
        if (s->isConst) {
            /* Deep-freeze const bindings at runtime as a safety net under
               the checker's static guarantees: no alias, however it was
               obtained, can mutate the value afterwards. Const names are
               excluded from slot fast paths above, so the environment cell
               always holds the bound value here. */
            auto freezeName = [&](const std::string& bound) {
                std::string v = temp();
                emit(v + " =l call $p_env_get(l " + env + ", l " + dataString(bound) + ")");
                emit("call $p_freeze(l " + v + ")");
            };
            if (s->kind == StmtKind::Assign && s->target && s->target->kind == ExprKind::Ident)
                freezeName(s->target->name);
            else if (s->kind == StmtKind::Destructure)
                for (const auto& bound : s->names) if (bound != "_") freezeName(bound);
        }
        if (markStmt) emit("call $p_pop(l " + mark + ")");
        if (root && s->kind == StmtKind::Assign && s->target && s->target->kind == ExprKind::Ident)
            knownEnvironmentNames_.insert(s->target->name);
    }
    --blockDepth_;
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
                emit("call $p_env_set_static(l " + env + ", l " + dataString(s.names[i]) + ", l " + element + ")");
            }
            break;
        }
        case StmtKind::Assign: case StmtKind::CompoundAssign: {
            if (s.kind == StmtKind::Assign && s.target && s.target->kind == ExprKind::Ident && stringBuilderSlots_.count(s.target->name)) {
                const std::string& name = s.target->name;
                if (s.expr && s.expr->kind == ExprKind::Binary && (s.expr->op == ".." || s.expr->op == "+") &&
                    s.expr->a && s.expr->a->kind == ExprKind::Ident && s.expr->a->name == name &&
                    s.expr->b && s.expr->b->kind == ExprKind::StringLit) {
                    std::string literal; bool constant = true;
                    for (const auto& part : s.expr->b->strParts) { if (part.expr) { constant = false; break; } literal += part.text; }
                    if (constant) {
                        std::string builder = temp(); emit(builder + " =l loadl " + stringBuilderSlots_.at(name));
                        emit("call $p_string_builder_append_literal(l " + builder + ", l " + dataString(literal) + ")");
                        break;
                    }
                }
                std::string initial = expr(*s.expr, env), builder = temp();
                emitStmtTypeCheck(s, initial);
                emit(builder + " =l call $p_string_builder_new(l " + initial + ")");
                emit("storel " + builder + ", " + stringBuilderSlots_.at(name));
                emit("call $p_env_set_static(l " + env + ", l " + dataString(name) + ", l " + initial + ")");
                break;
            }
            if (s.target && s.target->kind == ExprKind::Ident && guardedIntVars_.count(s.target->name)) {
                const std::string& name = s.target->name;
                const std::string& valueSlot = nativeIntSlots_.at(name);
                const std::string& activeSlot = guardedIntFlags_.at(name);
                auto setActive = [&](long value) { std::string flag = temp(); emit(flag + " =l copy " + std::to_string(value)); emit("storel " + flag + ", " + activeSlot); };
                if (s.kind == StmtKind::Assign && isNativeIntExpr(*s.expr)) {
                    std::string raw = nativeIntExpr(*s.expr), active = temp(), keep = label("guarded_keep_env"), update = label("guarded_update_env"), done = label("guarded_assign_done");
                    if (s.hasTypeAnn) { std::string boxed = temp(); emit(boxed + " =l call $p_int(l " + raw + ")"); emitStmtTypeCheck(s, boxed); }
                    emit(active + " =l loadl " + activeSlot); emit("jnz " + active + ", @" + keep + ", @" + update);
                    emitLabel(update); { std::string boxed = temp(); emit(boxed + " =l call $p_int(l " + raw + ")"); emit("call $p_env_set_static(l " + env + ", l " + dataString(name) + ", l " + boxed + ")"); }
                    emit("jmp @" + done); emitLabel(keep); emit("jmp @" + done); emitLabel(done);
                    emit("storel " + raw + ", " + valueSlot); setActive(1);
                    break;
                }
                if (s.kind == StmtKind::Assign) {
                    std::string value = expr(*s.expr, env), isInt = temp(), raw = temp(), asInt = label("guarded_assign_int"), other = label("guarded_assign_value"), done = label("guarded_assign_join");
                    emitStmtTypeCheck(s, value);
                    emit(isInt + " =l call $p_is_int(l " + value + ")"); emit("jnz " + isInt + ", @" + asInt + ", @" + other);
                    emitLabel(asInt); emit(raw + " =l call $p_as_int(l " + value + ")"); emit("storel " + raw + ", " + valueSlot); emit("call $p_env_set_static(l " + env + ", l " + dataString(name) + ", l " + value + ")"); setActive(1); emit("jmp @" + done);
                    emitLabel(other); emit("call $p_env_set_static(l " + env + ", l " + dataString(name) + ", l " + value + ")"); setActive(0); emit("jmp @" + done); emitLabel(done);
                    break;
                }
                auto hgIt = hoistedGuards_.find(&s);
                std::string hoistJoin;
                if (hgIt != hoistedGuards_.end()) {
                    /* Loop-invariant guard was computed before the loop: take
                       a raw unboxed fast path behind one predictable branch,
                       or fall through to the full dynamic protocol. */
                    const HoistedGuard& hg = hgIt->second;
                    std::string fastL = label("hoist_fast"), slowL = label("hoist_slow");
                    hoistJoin = label("hoist_join");
                    emit("jnz " + hg.ok + ", @" + fastL + ", @" + slowL);
                    emitLabel(fastL);
                    {
                        std::string lhs = temp(), rhsRaw, result = temp();
                        emit(lhs + " =l loadl " + valueSlot);
                        if (hg.usesLoopVar) {
                            rhsRaw = temp();
                            emit(rhsRaw + " =l loadl " + nativeIntSlots_.at(hg.loopVar));
                        } else {
                            std::string addr = temp();
                            emit(addr + " =l add " + hg.rhsPre + ", " + std::to_string((long long)offsetof(PValue, as.integer)));
                            rhsRaw = temp();
                            emit(rhsRaw + " =l loadl " + addr);
                        }
                        const std::string op = s.op.substr(0, s.op.size() - 1);
                        const std::string inst = op == "+" ? "add" : op == "-" ? "sub" : op == "*" ? "mul" : op == "%" ? "rem" :
                                                 op == "&" ? "and" : op == "|" ? "or" : op == "^" ? "xor" : op == "<<" ? "shl" : "sar";
                        emit(result + " =l " + inst + " " + lhs + ", " + rhsRaw);
                        emit("storel " + result + ", " + valueSlot);
                        emit("jmp @" + hoistJoin);
                    }
                    emitLabel(slowL);
                }
                std::string rhs = expr(*s.expr, env), rhsInt = temp(), active = temp(), isInt = temp(), canFast = temp();
                emit(rhsInt + " =l call $p_as_int(l " + rhs + ")"); emit(active + " =l loadl " + activeSlot); emit(isInt + " =l call $p_is_int(l " + rhs + ")");
                emit(canFast + " =l and " + active + ", " + isInt);
                if (s.op == "%=") { std::string nonzero = temp(), combined = temp(); emit(nonzero + " =l cnel " + rhsInt + ", 0"); emit(combined + " =l and " + canFast + ", " + nonzero); canFast = combined; }
                std::string fast = label("guarded_compound_fast"), slow = label("guarded_compound_slow"), done = label("guarded_compound_done");
                emit("jnz " + canFast + ", @" + fast + ", @" + slow); emitLabel(fast);
                {
                    std::string lhs = temp(), result = temp(); emit(lhs + " =l loadl " + valueSlot);
                    const std::string op = s.op.substr(0, s.op.size() - 1);
                    const std::string inst = op == "+" ? "add" : op == "-" ? "sub" : op == "*" ? "mul" : op == "%" ? "rem" :
                                             op == "&" ? "and" : op == "|" ? "or" : op == "^" ? "xor" : op == "<<" ? "shl" : "sar";
                    emit(result + " =l " + inst + " " + lhs + ", " + rhsInt); emit("storel " + result + ", " + valueSlot); emit("jmp @" + done);
                }
                emitLabel(slow);
                {
                    auto ident = std::make_unique<Expr>(ExprKind::Ident, s.pos); ident->name = name;
                    std::string lhs = expr(*ident, env), fn = s.op == "+=" ? "p_add" : s.op == "-=" ? "p_sub" : s.op == "*=" ? "p_mul" :
                                       s.op == "%=" ? "p_mod" : s.op == "&=" ? "p_bit_and" : s.op == "|=" ? "p_bit_or" :
                                       s.op == "^=" ? "p_bit_xor" : s.op == "<<=" ? "p_shift_left" : "p_shift_right";
                    std::string result = temp(), isResultInt = temp(), intLabel = label("guarded_result_int"), valueLabel = label("guarded_result_value"), join = label("guarded_result_join");
                    emit(result + " =l call $" + fn + "(l " + lhs + ", l " + rhs + ")"); emit("call $p_env_set_static(l " + env + ", l " + dataString(name) + ", l " + result + ")");
                    emit(isResultInt + " =l call $p_is_int(l " + result + ")"); emit("jnz " + isResultInt + ", @" + intLabel + ", @" + valueLabel);
                    emitLabel(intLabel); { std::string raw = temp(); emit(raw + " =l call $p_as_int(l " + result + ")"); emit("storel " + raw + ", " + valueSlot); setActive(1); } emit("jmp @" + join);
                    emitLabel(valueLabel); setActive(0); emit("jmp @" + join); emitLabel(join);
                }
                emit("jmp @" + done); emitLabel(done);
                if (!hoistJoin.empty()) emitLabel(hoistJoin);
                break;
            }
            if (s.kind == StmtKind::Assign && s.target && s.target->kind == ExprKind::Ident && nativeValueSlots_.count(s.target->name)) {
                std::string value = expr(*s.expr, env);
                emitStmtTypeCheck(s, value);
                emit("storel " + value + ", " + nativeValueSlots_.at(s.target->name));
                /* Root the container in the frame environment: the slot is a
                   borrowed fast-path copy, the environment keeps it alive for
                   the whole function scope (and visible to the cycle
                   collector as a root). Loop-slot locals are the exception:
                   discovery proves they are written once per iteration
                   before any read, never read outside the loop, and never
                   captured or exposed, so the slot is the only reader and
                   the environment store per iteration is unobservable. */
                if (!loopSlotBareVars_.count(s.target->name))
                    emit("call $p_env_set_static(l " + env + ", l " + dataString(s.target->name) + ", l " + value + ")");
                break;
            }
            if (s.target && s.target->kind == ExprKind::Ident && nativeIntSlots_.count(s.target->name) && isNativeIntExpr(*s.expr)) {
                std::string value = nativeIntExpr(*s.expr);
                if (s.kind == StmtKind::CompoundAssign) {
                    std::string old = temp(); emit(old + " =l loadl " + nativeIntSlots_.at(s.target->name));
                    const std::string op = s.op.substr(0, s.op.size() - 1);
                    if (op == "%" || op == "/") {
                        long long c;
                        if (!(constIntValue(*s.expr, c) && c != 0)) emitDivZeroGuard(value, op == "%");
                    }
                    long long cd = 0;
                    if ((op == "%" || op == "/") && constIntValue(*s.expr, cd) && cd > 0) {
                        value = emitGuardedConstDivMod(old, cd, op == "%");
                    } else {
                        const std::string inst = op == "+" ? "add" : op == "-" ? "sub" : op == "*" ? "mul" :
                                                 op == "%" ? "rem" : op == "&" ? "and" : op == "|" ? "or" :
                                                 op == "^" ? "xor" : op == "<<" ? "shl" : "sar";
                        std::string combined = temp(); emit(combined + " =l " + inst + " " + old + ", " + value); value = combined;
                    }
                }
                if (s.hasTypeAnn && !isIntAnn(s.typeAnn)) { std::string boxed = temp(); emit(boxed + " =l call $p_int(l " + value + ")"); emitStmtTypeCheck(s, boxed); }
                emit("storel " + value + ", " + nativeIntSlots_.at(s.target->name));
                break;
            }
            /* Slotted variable compound assignment: the old value comes from
               the slot (the environment cell still receives the result, so
               ownership/rooting are unchanged). Mirrors the generic path's
               evaluation order (RHS first) and operator mapping. */
            if (s.kind == StmtKind::CompoundAssign && s.target && s.target->kind == ExprKind::Ident &&
                nativeValueSlots_.count(s.target->name) && !nativeIntSlots_.count(s.target->name)) {
                std::string value = expr(*s.expr, env);
                std::string old = temp();
                emit(old + " =l loadl " + nativeValueSlots_.at(s.target->name));
                std::string op = s.op.substr(0, s.op.size() - 1);
                std::string fn = op == "+" ? "p_add" : op == "-" ? "p_sub" : op == "*" ? "p_mul" : "p_div";
                std::string combined = temp();
                emit(combined + " =l call $" + fn + "(l " + old + ", l " + value + ")");
                emitStmtTypeCheck(s, combined);
                emit("storel " + combined + ", " + nativeValueSlots_.at(s.target->name));
                emit("call $p_env_set_static(l " + env + ", l " + dataString(s.target->name) + ", l " + combined + ")");
                break;
            }
            /* Fused constant-key indexed compound assignment on an identifier
               container (`state["sum"] += delta`): the RHS is evaluated
               first (as in the generic path), the container identifier is
               evaluated once (a pure load/lookup with no side effects), and
               the runtime performs the read-add-store, updating a
               solely-owned integer map entry in place when possible. */
            if (s.kind == StmtKind::CompoundAssign && (s.op == "+=" || s.op == "-=") &&
                s.target && s.target->kind == ExprKind::Index && s.target->a &&
                s.target->a->kind == ExprKind::Ident && s.target->b &&
                s.target->b->kind == ExprKind::StringLit) {
                std::string constantKey; bool isConstantKey = true;
                for (const auto& part : s.target->b->strParts) {
                    if (part.expr) { isConstantKey = false; break; }
                    constantKey += part.text;
                }
                if (isConstantKey) {
                    /* `container[key] += len(x)`: hand the runtime the raw
                       value so the length never boxes on the fast path. */
                    const Expr* rhs = s.expr.get();
                    while (rhs && rhs->kind == ExprKind::Paren) rhs = rhs->a.get();
                    if (rhs && rhs->kind == ExprKind::Call && rhs->name == "len" && !rhs->a &&
                        rhs->args.size() == 1 && stableBuiltins_.count("len") &&
                        !inlineIntShadowedNames_.count("len")) {
                        std::string lenArg = expr(*rhs->args[0], env);
                        std::string obj = expr(*s.target->a, env);
                        emit("call $p_index_add_string_len(l " + obj + ", l " + dataString(constantKey) +
                             ", l " + lenArg + ", l " + (s.op == "-=" ? "1" : "0") + ")");
                        break;
                    }
                    std::string value = expr(*s.expr, env);
                    std::string obj = expr(*s.target->a, env);
                    emit("call $p_index_add_string(l " + obj + ", l " + dataString(constantKey) +
                         ", l " + value + ", l " + (s.op == "-=" ? "1" : "0") + ")");
                    break;
                }
            }
            /* Fused runtime-key indexed compound assignment (`state[word] += k`
               with an integer RHS): the key is a boxed value (not a compile-time
               string literal), so route through p_index_add, which performs the
               read-add-store and mutates a solely-owned integer map entry in
               place. Evaluation order matches the generic path (RHS, container,
               key). Only fires when the RHS is a proven native integer, so delta
               is passed unboxed. */
            if (s.kind == StmtKind::CompoundAssign && (s.op == "+=" || s.op == "-=") &&
                s.target && s.target->kind == ExprKind::Index && s.target->a && s.target->b &&
                s.expr && isNativeIntExpr(*s.expr)) {
                std::string value = nativeIntExpr(*s.expr);
                std::string obj = expr(*s.target->a, env);
                std::string key = expr(*s.target->b, env);
                emit("call $p_index_add(l " + obj + ", l " + key + ", l " + value + ", l " +
                     (s.op == "-=" ? "1" : "0") + ")");
                break;
            }
            /* Guarded integer indexed assignment (`xs[i] = v` with proven
               integer index and value): evaluation order matches the generic
               path (RHS, container, index); the fast path stores into the
               packed buffer in place, and p_index_set_int covers append,
               widening, promotion, non-list containers and errors. */
            if (s.kind == StmtKind::Assign && s.target && s.target->kind == ExprKind::Index &&
                s.target->a && s.target->b && s.expr &&
                isNativeIntExpr(*s.target->b) &&
                (isNativeIntExpr(*s.expr) || s.expr->kind == ExprKind::BoolLit)) {
                std::string value;
                const bool boolean = s.expr->kind == ExprKind::BoolLit;
                if (boolean) {
                    value = temp();
                    emit(value + " =l copy " + std::string(s.expr->boolVal ? "1" : "0"));
                } else {
                    value = nativeIntExpr(*s.expr);
                }
                std::string obj = expr(*s.target->a, env);
                std::string rawIndex = nativeIntExpr(*s.target->b);
                if (allowUnlockedMapReads_) emitGuardedIntListIndexSet(obj, rawIndex, value, boolean);
                else emit(std::string("call $") + (boolean ? "p_index_set_bool" : "p_index_set_int") + "(l " + obj + ", l " + rawIndex + ", l " + value + ")");
                break;
            }
            std::string value = expr(*s.expr, env);
            if (s.kind == StmtKind::CompoundAssign) {
                std::string old;
                if (s.target->kind == ExprKind::Ident) { old = temp(); emit(old + " =l call $p_env_get(l " + env + ", l " + dataString(s.target->name) + ")"); }
                else if (s.target->kind == ExprKind::Field) { std::string obj=expr(*s.target->a,env); old=temp(); emit(old+" =l call $p_field(l "+obj+", l "+dataString(s.target->name)+")"); }
                else {
                    std::string obj=expr(*s.target->a,env); old=temp();
                    std::string constantKey; bool isConstantKey=s.target->b && s.target->b->kind==ExprKind::StringLit;
                    if (isConstantKey) for (const auto& part : s.target->b->strParts) { if (part.expr) { isConstantKey=false; break; } constantKey+=part.text; }
                    if (isConstantKey) emit(old+" =l call $p_index_string(l "+obj+", l "+dataString(constantKey)+")");
                    else { std::string key=expr(*s.target->b,env); emit(old+" =l call $p_index(l "+obj+", l "+key+")"); }
                }
                std::string op=s.op.substr(0,s.op.size()-1),fn=op=="+"?"p_add":op=="-"?"p_sub":op=="*"?"p_mul":"p_div";
                std::string combined=temp();emit(combined+" =l call $"+fn+"(l "+old+", l "+value+")");value=combined;
            }
            if(s.target->kind==ExprKind::Ident){
                emitStmtTypeCheck(s, value);
                emit("call $p_env_set_static(l "+env+", l "+dataString(s.target->name)+", l "+value+")");
            }
            else if(s.target->kind==ExprKind::Field){std::string obj=expr(*s.target->a,env);emit("call $p_field_set(l "+obj+", l "+dataString(s.target->name)+", l "+value+")");}
            else {
                std::string obj=expr(*s.target->a,env);
                std::string constantKey; bool isConstantKey=s.target->b && s.target->b->kind==ExprKind::StringLit;
                if (isConstantKey) for (const auto& part : s.target->b->strParts) { if (part.expr) { isConstantKey=false; break; } constantKey+=part.text; }
                if (isConstantKey) emit("call $p_index_set_string(l "+obj+", l "+dataString(constantKey)+", l "+value+")");
                else { std::string key=expr(*s.target->b,env);emit("call $p_index_set(l "+obj+", l "+key+", l "+value+")"); }
            }
            break;
        }
        case StmtKind::Import: {
            auto keyIt = importKeys_.find(s.modPath);
            std::string key = keyIt == importKeys_.end() ? s.modPath : keyIt->second;
            std::string mod = temp();
            emit(mod + " =l call $p_require(l " + dataString(key) + ")");
            if (s.reexport) {
                std::string exportsEnv = temp();
                emit(exportsEnv + " =l call $p_module_exports_env(l " + env + ")");
                for (const auto& pr : s.modNames)
                    emit("call $p_module_reexport(l " + mod + ", l " + dataString(pr.first) + ", l " + exportsEnv + ", l " + dataString(pr.second) + ")");
            } else {
                if (!s.modLocal.empty())
                    emit("call $p_env_define_static(l " + env + ", l " + dataString(s.modLocal) + ", l " + mod + ")");
                for (const auto& pr : s.modNames)
                    emit("call $p_module_bind(l " + mod + ", l " + dataString(pr.first) + ", l " + env + ", l " + dataString(pr.second) + ")");
            }
            break;
        }
        case StmtKind::ExprStmt: (void)expr(*s.expr,env); break;
        case StmtKind::Return: {
            std::string v;
            if (s.expr) v = expr(*s.expr, env);
            else { v = temp(); emit(v + " =l call $p_nil()"); }
            if (!fnReturnType_.empty()) emitTypeCheck(v, fnReturnType_);
            releaseStringBuilders();
            if (armFlow_) {
                emit("call $p_flow_return(l " + v + ")");
                std::string nilv = temp(), done = temp();
                emit(nilv + " =l call $p_nil()");
                emit(done + " =l call $p_exit(l " + nilv + ", l " + fnMark_ + ")");
                emit("ret " + done);
            } else {
                std::string done = temp();
                emit(done + " =l call $p_exit(l " + v + ", l " + fnMark_ + ")");
                emit("ret " + done);
            }
            emitLabel(label("after_return"));
            break;
        }
        case StmtKind::If: {
            std::string truth;
            if (isNativeBoolExpr(*s.expr)) truth = nativeBoolExpr(*s.expr, env);
            else if (emitTypeTestTruth(*s.expr, env, truth)) {}
            else { std::string cond=expr(*s.expr,env);truth=temp();emit(truth+" =l call $p_truthy(l "+cond+")"); }
            std::string yes=label("if_yes"),no=label("if_no"),join=label("if_join");emit("jnz "+truth+", @"+yes+", @"+no);emitLabel(yes);
            std::string child=env;if(needsChildEnvironment(s.body)){child=temp();emit(child+" =l call $p_env_new(l "+env+")");}block(s.body,child);emit("jmp @"+join);emitLabel(no);
            if(!s.elseBody.empty()){std::string other=env;if(needsChildEnvironment(s.elseBody)){other=temp();emit(other+" =l call $p_env_new(l "+env+")");}block(s.elseBody,other);}
            emit("jmp @"+join);emitLabel(join);break;
        }
        case StmtKind::While: {
            std::string cond=label("while_cond"),body=label("while_body"),end=label("while_end"),exit=label("while_exit");
            auto savedGuards = std::move(hoistedGuards_);
            hoistedGuards_.clear();
            fastOkTemp_.clear();
            emitHoistedGuards(s.body, "", false, false, env);
            const bool markBody = loopBodyMayAllocate(s.body);
            const bool reuseEnvironment = needsChildEnvironment(s.body) &&
                                          canReuseIterationEnvironment(s.body, "", "");
            /* Slotted loop locals keep their environment entry across
               iterations: eligibility guarantees the slot (and cell) are
               rewritten before any read in each iteration, so keeping the
               cell loses no reset semantics that are observable. */
            std::string keepFirst = "0", keepSecond = "0";
            bool skipReset = false;
            if (reuseEnvironment) {
                int kept = 0;
                for (const auto& sub : s.body) {
                    if (sub->kind != StmtKind::Assign || !sub->target ||
                        sub->target->kind != ExprKind::Ident ||
                        !loopSlotVars_.count(sub->target->name)) continue;
                    if (kept == 0) keepFirst = dataString(sub->target->name);
                    else if (kept == 1) keepSecond = dataString(sub->target->name);
                    kept++;
                }
                /* When every identifier assignment in the body targets a
                   name whose cell already lives outside the iteration
                   environment (or is a kept slotted local), the reset call
                   would only walk kept entries: skip it entirely. Any
                   destructure/for or other new binding keeps the reset. */
                skipReset = true;
                std::function<void(const Stmt&)> checkBody = [&](const Stmt& sub) {
                    if (!skipReset) return;
                    if (sub.kind == StmtKind::Destructure || sub.kind == StmtKind::For) { skipReset = false; return; }
                    if ((sub.kind == StmtKind::Assign || sub.kind == StmtKind::CompoundAssign) &&
                        sub.target && sub.target->kind == ExprKind::Ident) {
                        const std::string& name = sub.target->name;
                        if (!loopSlotVars_.count(name) && !nativeIntVars_.count(name) &&
                            !nativeValueVars_.count(name) && !paramSlotVars_.count(name) &&
                            !guardedIntVars_.count(name) && !stringBuilderVars_.count(name) &&
                            !knownEnvironmentNames_.count(name)) skipReset = false;
                    }
                    for (const auto& nested : sub.body) checkBody(*nested);
                    for (const auto& nested : sub.elseBody) checkBody(*nested);
                    for (const auto& nested : sub.finallyBody) checkBody(*nested);
                };
                for (const auto& sub : s.body) checkBody(*sub);
            }
            std::string child = env;
            if (reuseEnvironment) {
                child = temp();
                emit(child + " =l call $p_env_new(l " + env + ")");
            }
            std::string iterMark;
            if (markBody) iterMark=temp();
            emit("jmp @"+cond);emitLabel(cond);
            /* Mark before evaluating the condition: in env-framed bodies
               the condition's own temporaries register on the resource
               stack, and marking only the body would accumulate one set
               per iteration (every GC cycle then rescans the whole stack:
               quadratic). Pops remain on the body-exit, break/continue,
               and loop-exit edges below. */
            if (markBody) emit(iterMark+" =l call $p_mark()");
            std::string truth;
            if (isNativeBoolExpr(*s.expr)) truth=nativeBoolExpr(*s.expr, env);
            else if (emitTypeTestTruth(*s.expr, env, truth)) {}
            else { std::string value=expr(*s.expr,env);truth=temp();emit(truth+" =l call $p_truthy(l "+value+")"); }
            emit("jnz "+truth+", @"+body+", @"+exit);emitLabel(body);
            if (reuseEnvironment && !skipReset) emit("call $p_env_reset_iteration(l " + child + ", l " + keepFirst + ", l " + keepSecond + ")");
            else if (!reuseEnvironment && needsChildEnvironment(s.body)) { child=temp();emit(child+" =l call $p_env_new(l "+env+")"); }
            loops_.push_back({cond,end,iterMark});block(s.body,child);loops_.pop_back();
            if (markBody) emit("call $p_pop(l "+iterMark+")");
            emit("jmp @"+cond);emitLabel(exit);
            if (markBody) emit("call $p_pop(l "+iterMark+")");
            emitLabel(end);
            hoistedGuards_ = std::move(savedGuards);
            break;
        }
        case StmtKind::For: {
            const bool fastLoop = fastForStmts_.count(&s) != 0;
            const bool reuseEnvironment = canReuseIterationEnvironment(s.body, s.name, s.name2);
            const std::string keepFirst = s.name == "_" ? "0" : dataString(s.name);
            const std::string keepSecond = s.name2.empty() || s.name2 == "_" ? "0" : dataString(s.name2);
            auto savedGuards = std::move(hoistedGuards_);
            hoistedGuards_.clear();
            fastOkTemp_.clear();
            const Expr* rangeLo = nullptr, *rangeHi = nullptr;
            const bool nativeRangeLoop = rangeForBounds(s, rangeLo, rangeHi);
            if (s.numericFor || nativeRangeLoop) {
                const Expr* loExpr = s.numericFor ? s.expr.get() : rangeLo;
                const Expr* hiExpr = s.numericFor ? s.expr2.get() : rangeHi;
                std::string start=temp(),limit=temp();
                if (loExpr) { std::string lo=expr(*loExpr,env); emit(start+" =l call $p_as_int(l "+lo+")"); }
                else emit(start+" =l copy 0");
                std::string hi=expr(*hiExpr,env);
                emit(limit+" =l call $p_as_int(l "+hi+")");
                /* Python's range(a, b) is exclusive (i < b); Piskra's native
                   for-counter is inclusive (i <= hi). Shift the upper bound down
                   by one so iteration matches range() exactly. */
                if (nativeRangeLoop) emit(limit+" =l sub "+limit+", 1");
                std::string slot=temp();emit(slot+" =l alloc8 8");emit("storel "+start+", "+slot);
                std::string child;
                if (reuseEnvironment) { child=temp();emit(child+" =l call $p_env_new(l "+env+")"); }
                std::string cond=label("nfor_cond"),body=label("nfor_body"),cont=label("nfor_cont"),end=label("nfor_end");
                emitHoistedGuards(s.body, s.name, true, fastLoop, env);
                emit("jmp @"+cond);emitLabel(cond);
                std::string i=temp(),cmp=temp();emit(i+" =l loadl "+slot);emit(cmp+" =l cslel "+i+", "+limit);emit("jnz "+cmp+", @"+body+", @"+end);emitLabel(body);
                const bool markBody = loopBodyMayAllocate(s.body);
                std::string iterMark;
                if (markBody) { iterMark=temp(); emit(iterMark+" =l call $p_mark()"); }
                if (fastLoop) {
                    /* loop variable lives in its guarded native slot; the
                       environment never observes it, so no reset/define. */
                    emit("storel "+i+", "+nativeIntSlots_.at(s.name));
                    std::string one=temp();emit(one+" =l copy 1");emit("storel "+one+", "+guardedIntFlags_.at(s.name));
                } else {
                    if (reuseEnvironment) emit("call $p_env_reset_iteration(l "+child+", l "+keepFirst+", l "+keepSecond+")");
                    else { child=temp();emit(child+" =l call $p_env_new(l "+env+")"); }
                    if(s.name!="_"){std::string val=temp();emit(val+" =l call $p_int(l "+i+")");emit("call $p_env_define_static(l "+child+", l "+dataString(s.name)+", l "+val+")");}
                }
                loops_.push_back({cont,end,iterMark});
                auto savedBindings = nativeIntBindings_;
                if (fastLoop || loopBindingSafe(s)) nativeIntBindings_[s.name] = i;
                block(s.body,child);
                nativeIntBindings_ = std::move(savedBindings);
                loops_.pop_back();if (markBody) emit("call $p_pop(l "+iterMark+")");emitLabel(cont);std::string next=temp();emit(next+" =l add "+i+", 1");emit("storel "+next+", "+slot);emit("jmp @"+cond);emitLabel(end);
                hoistedGuards_ = std::move(savedGuards);
            } else {
                std::string seq=expr(*s.expr2,env),slot=temp(),zero=temp();emit(slot+" =l alloc8 8");emit(zero+" =l copy 0");emit("storel "+zero+", "+slot);
                { std::string resolved = temp(); emit(resolved + " =l call $p_iter_resolve(l " + seq + ")"); seq = resolved; }
                bool canHoistCount = s.expr2->kind == ExprKind::Ident && nativeValueVars_.count(s.expr2->name);
                std::function<bool(const Expr&)> hasSideEffectCall = [&](const Expr& e) {
                    if (e.kind == ExprKind::Call || (e.kind == ExprKind::Unary && (e.op == "spawn" || e.op == "parallel"))) return true;
                    if (e.a && hasSideEffectCall(*e.a)) return true;
                    if (e.b && hasSideEffectCall(*e.b)) return true;
                    for (const auto& a : e.args) if (a && hasSideEffectCall(*a)) return true;
                    for (const auto& p : e.strParts) if (p.expr && hasSideEffectCall(*p.expr)) return true;
                    for (const auto& c : e.comprehension) { if (c.iterable && hasSideEffectCall(*c.iterable)) return true; for (const auto& f : c.filters) if (f && hasSideEffectCall(*f)) return true; }
                    return false;
                };
                std::function<bool(const std::vector<StmtPtr>&)> mutatesSequence = [&](const std::vector<StmtPtr>& body) {
                    for (const auto& stmt : body) {
                        if ((stmt->expr && hasSideEffectCall(*stmt->expr)) || (stmt->expr2 && hasSideEffectCall(*stmt->expr2)) ||
                            (stmt->target && hasSideEffectCall(*stmt->target))) return true;
                        if (stmt->target && stmt->target->kind == ExprKind::Ident && stmt->target->name == s.expr2->name) return true;
                        if (stmt->target && (stmt->target->kind == ExprKind::Index || stmt->target->kind == ExprKind::Field)) return true;
                        if (mutatesSequence(stmt->body) || mutatesSequence(stmt->elseBody) || mutatesSequence(stmt->finallyBody)) return true;
                    }
                    return false;
                };
                canHoistCount = canHoistCount && reuseEnvironment && !mutatesSequence(s.body);
                std::string countSlot;
                if (canHoistCount) { countSlot=temp(); emit(countSlot+" =l call $p_iter_count(l "+seq+")"); }
                std::string child;
                if (reuseEnvironment) { child=temp();emit(child+" =l call $p_env_new(l "+env+")"); }
                if (fastLoop) {
                    /* fastOk: the sequence is a non-null integer-only list, so
                       every element the loop sees is a raw int. Stability is
                       guaranteed because the body cannot call or mutate.
                       Packed lists (width < 8) are widened once here so the
                       unboxed 8-byte element loads below are always valid. */
                    std::string tagw=temp(),isL=temp(),ioaddr=temp(),io=temp(),hasIo=temp(),ok=temp();
                    emitTagOf(tagw, seq);
                    emit(isL+" =l ceql "+tagw+", "+std::to_string((int)V_LIST));
                    emit(ioaddr+" =l add "+seq+", "+std::to_string((long long)offsetof(PValue, as.list.storageKind)));
                    emit(io+" =l loadw "+ioaddr);
                    emit(hasIo+" =l ceql "+io+", 1");
                    emit(ok+" =l and "+isL+", "+hasIo);
                    fastOkTemp_ = ok;
                }
                std::string cond=label("for_cond"),body=label("for_body"),cont=label("for_cont"),end=label("for_end");
                emitHoistedGuards(s.body, s.name, false, fastLoop, env);
                emit("jmp @"+cond);emitLabel(cond);std::string i=temp(),count=temp(),cmp=temp();emit(i+" =l loadl "+slot);
                if(canHoistCount) emit(count+" =l copy "+countSlot); else emit(count+" =l call $p_iter_count(l "+seq+")");
                emit(cmp+" =l csltl "+i+", "+count);emit("jnz "+cmp+", @"+body+", @"+end);emitLabel(body);
                const bool markBody = loopBodyMayAllocate(s.body);
                std::string iterMark;
                if (markBody) { iterMark=temp(); emit(iterMark+" =l call $p_mark()"); }
                if (fastLoop) {
                    /* Unboxed element read with a per-iteration guard that
                       falls back to the boxed bind path if the sequence stops
                       being an integer-only list or the index leaves range. */
                    std::string k1=label("for_xchk1"),k2=label("for_xchk2"),fx=label("for_fastx"),sx=label("for_slowx"),xd=label("for_xdone");
                    std::string tagw=temp(),isL=temp();
                    emitTagOf(tagw, seq);
                    emit(isL+" =l ceql "+tagw+", "+std::to_string((int)V_LIST));
                    emit("jnz "+isL+", @"+k1+", @"+sx);
                    emitLabel(k1);
                    std::string ioaddr=temp(),io=temp(),hasIo=temp();
                    emit(ioaddr+" =l add "+seq+", "+std::to_string((long long)offsetof(PValue, as.list.storageKind)));
                    emit(io+" =l loadw "+ioaddr);
                    emit(hasIo+" =l ceql "+io+", 1");
                    emit("jnz "+hasIo+", @"+k2+", @"+sx);
                    emitLabel(k2);
                    std::string lenaddr=temp(),len=temp(),inb=temp();
                    emit(lenaddr+" =l add "+seq+", "+std::to_string((long long)offsetof(PValue, as.list.len)));
                    emit(len+" =l loadl "+lenaddr);
                    emit(inb+" =l csltl "+i+", "+len);
                    emit("jnz "+inb+", @"+fx+", @"+sx);
                    emitLabel(fx);
                    {
                        /* Element load is width-aware: packed lists (1/2/4-byte
                           elements) stay packed — sign-extending loads, no
                           widen pass — so iteration keeps the small working
                           set. The width cannot change inside the loop (the
                           body cannot mutate), so the branches predict. */
                        std::string itemsaddr=temp(),items=temp(),waddr=temp(),w=temp();
                        std::string c1=temp(),c2=temp(),c4=temp(),sh=temp(),addr=temp(),raw=temp(),one=temp();
                        std::string n1=label("for_wn1"),n2=label("for_wn2");
                        std::string pw1=label("for_pw1"),pw2=label("for_pw2"),pw4=label("for_pw4"),pw8=label("for_pw8"),pdone=label("for_pdone");
                        emit(itemsaddr+" =l add "+seq+", "+std::to_string((long long)offsetof(PValue, as.list.intItems)));
                        emit(items+" =l loadl "+itemsaddr);
                        emit(waddr+" =l add "+seq+", "+std::to_string((long long)offsetof(PValue, as.list.width)));
                        emit(w+" =l loadw "+waddr);
                        emit(c1+" =l ceql "+w+", 1");
                        emit("jnz "+c1+", @"+pw1+", @"+n1);
                        emitLabel(n1);
                        emit(c2+" =l ceql "+w+", 2");
                        emit("jnz "+c2+", @"+pw2+", @"+n2);
                        emitLabel(n2);
                        emit(c4+" =l ceql "+w+", 4");
                        emit("jnz "+c4+", @"+pw4+", @"+pw8);
                        emitLabel(pw8);
                        emit(sh+" =l shl "+i+", 3");
                        emit(addr+" =l add "+items+", "+sh);
                        emit(raw+" =l loadl "+addr);
                        emit("jmp @"+pdone);
                        emitLabel(pw1);
                        emit(addr+" =l add "+items+", "+i);
                        emit(raw+" =l loadsb "+addr);
                        emit("jmp @"+pdone);
                        emitLabel(pw2);
                        emit(sh+" =l shl "+i+", 1");
                        emit(addr+" =l add "+items+", "+sh);
                        emit(raw+" =l loadsh "+addr);
                        emit("jmp @"+pdone);
                        emitLabel(pw4);
                        emit(sh+" =l shl "+i+", 2");
                        emit(addr+" =l add "+items+", "+sh);
                        emit(raw+" =l loadsw "+addr);
                        emitLabel(pdone);
                        emit("storel "+raw+", "+nativeIntSlots_.at(s.name));
                        emit(one+" =l copy 1");emit("storel "+one+", "+guardedIntFlags_.at(s.name));
                        emit("jmp @"+xd);
                    }
                    emitLabel(sx);
                    if (s.name2.empty()) {
                        std::string value = temp();
                        emit(value + " =l call $p_env_bind_iter_value(l " + child + ", l " + seq + ", l " + i + ", l " + dataString(s.name) + ")");
                        emit("storel " + value + ", " + fastLoopValueSlots_.at(s.name));
                    } else emit("call $p_env_bind_iter(l "+child+", l "+seq+", l "+i+", l "+dataString(s.name) + ", l "+dataString(s.name2)+", l 1)");
                    { std::string zero=temp();emit(zero+" =l copy 0");emit("storel "+zero+", "+guardedIntFlags_.at(s.name)); }
                    emitLabel(xd);
                } else if (reuseEnvironment) {
                    if(s.name2.empty()) emit("call $p_env_bind_iter(l "+child+", l "+seq+", l "+i+", l "+(s.name=="_"?"0":dataString(s.name)) + ", l 0, l 0)");
                    else emit("call $p_env_bind_iter(l "+child+", l "+seq+", l "+i+", l "+(s.name=="_"?"0":dataString(s.name)) + ", l "+(s.name2=="_"?"0":dataString(s.name2))+", l 1)");
                } else {
                    child=temp();emit(child+" =l call $p_env_new(l "+env+")");
                    if(s.name2.empty()){
                        if(s.name!="_"){std::string v=temp();emit(v+" =l call $p_iter_value(l "+seq+", l "+i+")");emit("call $p_env_define_static(l "+child+", l "+dataString(s.name)+", l "+v+")");}
                    } else {
                        std::string k=temp(),v=temp();emit(k+" =l call $p_iter_key(l "+seq+", l "+i+")");emit(v+" =l call $p_iter_value(l "+seq+", l "+i+")");
                        emit("call $p_env_define_static(l "+child+", l "+dataString(s.name)+", l "+k+")");
                        emit("call $p_env_define_static(l "+child+", l "+dataString(s.name2)+", l "+v+")");
                    }
                }
                loops_.push_back({cont,end,iterMark});block(s.body,child);loops_.pop_back();if (markBody) emit("call $p_pop(l "+iterMark+")");emitLabel(cont);std::string next=temp();emit(next+" =l add "+i+", 1");emit("storel "+next+", "+slot);emit("jmp @"+cond);emitLabel(end);
                hoistedGuards_ = std::move(savedGuards);
            }
            break;
        }
        case StmtKind::Break:
            if(!loops_.empty()){if(!loops_.back().mark.empty())emit("call $p_pop(l "+loops_.back().mark+")");emit("jmp @"+loops_.back().end);emitLabel(label("after_break"));}
            else if (armFlow_) { emitFlowReturnless("$p_flow_break"); }
            break;
        case StmtKind::Continue:
            if(!loops_.empty()){if(!loops_.back().mark.empty())emit("call $p_pop(l "+loops_.back().mark+")");emit("jmp @"+loops_.back().cont);emitLabel(label("after_continue"));}
            else if (armFlow_) { emitFlowReturnless("$p_flow_continue"); }
            break;
        case StmtKind::Try: {
            /* Structured error handling. The try/catch/finally arms were
               compiled up front as ordinary closures over the current
               environment; p_try_exec owns unwinding, catch dispatch, finally
               ordering and return/break/continue propagation. Afterwards the
               outcome is re-raised in the enclosing context. */
            auto arms = tryArms_.find(&s);
            if (arms == tryArms_.end()) break;
            const TryArms& a = arms->second;
            std::string tryClosure = temp(), catchClosure = temp(), finallyClosure = temp();
            emit(tryClosure + " =l call $p_function(l " + fnName(a.tryId) + ", l " + env + ", l " + dataString("") + ", l 0, l 0, l 0)");
            if (a.catchId >= 0) emit(catchClosure + " =l call $p_function(l " + fnName(a.catchId) + ", l " + env + ", l " + dataString("0") + ", l 1, l 0, l 0)");
            else emit(catchClosure + " =l call $p_nil()");
            if (a.finallyId >= 0) emit(finallyClosure + " =l call $p_function(l " + fnName(a.finallyId) + ", l " + env + ", l " + dataString("") + ", l 0, l 0, l 0)");
            else emit(finallyClosure + " =l call $p_nil()");
            std::string stSlot = temp(), valSlot = temp(), errSlot = temp();
            emit(stSlot + " =l alloc8 8");
            emit(valSlot + " =l alloc8 8");
            emit(errSlot + " =l alloc8 8");
            emit("call $p_try_exec(l " + tryClosure + ", l " + catchClosure + ", l " + finallyClosure + ", l " + stSlot + ", l " + valSlot + ", l " + errSlot + ")");
            std::string st = temp(), val = temp(), err = temp();
            emit(st + " =l loadl " + stSlot);
            emit(val + " =l loadl " + valSlot);
            emit(err + " =l loadl " + errSlot);
            std::string isReturn = label("try_ret"), isBreak = label("try_break"), isCont = label("try_cont"),
                        isExc = label("try_exc"), doneL = label("try_done");
            std::string c1 = temp(), c2 = temp(), c3 = temp(), c4 = temp();
            std::string n1 = label("try_n1"), n2 = label("try_n2"), n3 = label("try_n3");
            emit(c1 + " =l ceql " + st + ", " + std::to_string(P_TRY_RETURN));
            emit("jnz " + c1 + ", @" + isReturn + ", @" + n1);
            emitLabel(n1);
            emit(c2 + " =l ceql " + st + ", " + std::to_string(P_TRY_BREAK));
            emit("jnz " + c2 + ", @" + isBreak + ", @" + n2);
            emitLabel(n2);
            emit(c3 + " =l ceql " + st + ", " + std::to_string(P_TRY_CONTINUE));
            emit("jnz " + c3 + ", @" + isCont + ", @" + n3);
            emitLabel(n3);
            emit(c4 + " =l ceql " + st + ", " + std::to_string(P_TRY_EXCEPTION));
            emit("jnz " + c4 + ", @" + isExc + ", @" + doneL);
            emitLabel(isReturn);
            releaseStringBuilders();
            if (armFlow_) {
                emit("call $p_flow_return(l " + val + ")");
                std::string nv = temp(), res = temp();
                emit(nv + " =l call $p_nil()");
                emit(res + " =l call $p_exit(l " + nv + ", l " + fnMark_ + ")");
                emit("ret " + res);
            } else {
                std::string res = temp();
                emit(res + " =l call $p_exit(l " + val + ", l " + fnMark_ + ")");
                emit("ret " + res);
            }
            emitLabel(label("try_after_ret"));
            emitLabel(isBreak);
            if (!loops_.empty()) {
                if (!loops_.back().mark.empty()) emit("call $p_pop(l " + loops_.back().mark + ")");
                emit("jmp @" + loops_.back().end);
            } else if (armFlow_) {
                emitFlowReturnless("$p_flow_break");
            } else {
                emit("jmp @" + doneL);
            }
            emitLabel(label("try_after_break"));
            emitLabel(isCont);
            if (!loops_.empty()) {
                if (!loops_.back().mark.empty()) emit("call $p_pop(l " + loops_.back().mark + ")");
                emit("jmp @" + loops_.back().cont);
            } else if (armFlow_) {
                emitFlowReturnless("$p_flow_continue");
            } else {
                emit("jmp @" + doneL);
            }
            emitLabel(label("try_after_cont"));
            emitLabel(isExc);
            emit("call $p_rethrow(l " + err + ")");
            emitLabel(doneL);
            break;
        }
        case StmtKind::Block: {std::string child=env;if(needsChildEnvironment(s.body)){child=temp();emit(child+" =l call $p_env_new(l "+env+")");}block(s.body,child);break;}
        default: break;
    }
}

/* Sets a pending break/continue flow and returns from the current try-arm
   function through its resource frame so `finally` can run in the caller. */
void DynamicCodegen::emitFlowReturnless(const char* flowFn) {
    releaseStringBuilders();
    emit(std::string("call ") + flowFn + "()");
    std::string nv = temp(), res = temp();
    emit(nv + " =l call $p_nil()");
    emit(res + " =l call $p_exit(l " + nv + ", l " + fnMark_ + ")");
    emit("ret " + res);
    emitLabel(label("after_flow"));
}
std::string DynamicCodegen::emitFunction(const FuncDef& fn) {
    auto found=functionIds_.find(&fn);if(found==functionIds_.end())return "";
    // Concurrency is a property of this function's body, not the whole file.
    // Keep local loop/integer optimizations available in isolated worker
    // functions even when the entry point launches them concurrently.
    hasConcurrency_ = containsConcurrencyInStmts(fn.body);
    inlineIntShadowedNames_.clear();
    for (const auto& param : fn.params) inlineIntShadowedNames_.insert(param.name);
    std::function<void(const std::vector<StmtPtr>&)> collectShadowed = [&](const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) {
            if (stmt->kind == StmtKind::For) {
                inlineIntShadowedNames_.insert(stmt->name);
                if (!stmt->name2.empty()) inlineIntShadowedNames_.insert(stmt->name2);
            }
            if (stmt->kind == StmtKind::Destructure)
                for (const auto& name : stmt->names) inlineIntShadowedNames_.insert(name);
            collectShadowed(stmt->body);
            collectShadowed(stmt->elseBody);
        }
    };
    collectShadowed(fn.body);
    knownEnvironmentNames_.clear();
    blockDepth_ = 0;
    for (const auto& name : {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"})
        knownEnvironmentNames_.insert(name);
    for (const auto& function : program_.funcs) if (!function.extension) knownEnvironmentNames_.insert(function.name);
    for (const auto& param : fn.params) knownEnvironmentNames_.insert(param.name);
    nativeValueSlots_.clear();
    stringBuilderSlots_.clear();
    guardedIntFlags_.clear();
    fastLoopValueSlots_.clear();
    nativeIntBindings_.clear();
    nativeIntVars_.clear(); nativeIntSlots_.clear();
    paramSlotVars_.clear(); paramNoEnvVars_.clear(); loopSlotVars_.clear(); loopSlotBareVars_.clear(); rootSlotVars_.clear();
    discoverLiteralFacts(fn);
    discoverNativeValueLocals(fn);
    discoverNativeIntLocals(fn);
    discoverGuardedIntLocals(fn);
    discoverStringBuilders(fn);
    discoverSlotLocals(fn);
    knownEnvironmentNames_.insert(stringBuilderVars_.begin(), stringBuilderVars_.end());
    if (moduleMode_) {
        /* Exported and imported bindings live in shared environment cells
           (live module bindings): they must never be mirrored into raw
           slots or folded from literal facts, or other modules would see
           stale values. Erase them from every slot/fact set so reads and
           writes take the environment path. */
        std::set<std::string> moduleBoundNames = exportedNames_;
        moduleBoundNames.insert(importedNames_.begin(), importedNames_.end());
        for (const auto& boundName : moduleBoundNames) {
            nativeIntVars_.erase(boundName); nativeIntSlots_.erase(boundName);
            nativeIntBindings_.erase(boundName);
            guardedIntVars_.erase(boundName); guardedIntFlags_.erase(boundName);
            nativeValueVars_.erase(boundName); nativeValueSlots_.erase(boundName);
            stringBuilderVars_.erase(boundName); stringBuilderSlots_.erase(boundName);
            loopSlotVars_.erase(boundName); loopSlotBareVars_.erase(boundName);
            rootSlotVars_.erase(boundName);
            paramSlotVars_.erase(boundName); paramNoEnvVars_.erase(boundName);
            constIntValues_.erase(boundName); literalMapIntFields_.erase(boundName);
            literalListIntValues_.erase(boundName); literalLengths_.erase(boundName);
            knownEnvironmentNames_.insert(boundName);
            inlineIntShadowedNames_.insert(boundName);
        }
    }
    discoverFastForLoops(fn);
    {
        /* try/catch/finally arms observe bindings through environments, so a
           function containing a Try statement keeps every binding in its
           environment (no unboxed-slot shortcuts that skip environment
           writes). The dynamic path is the correctness fallback. */
        bool hasTry = false;
        std::function<void(const std::vector<StmtPtr>&)> scanTry = [&](const std::vector<StmtPtr>& body) {
            for (const auto& st : body) {
                if (st->kind == StmtKind::Try) hasTry = true;
                scanTry(st->body); scanTry(st->elseBody); scanTry(st->finallyBody);
            }
        };
        scanTry(fn.body);
        if (hasTry) {
            nativeIntVars_.clear(); nativeIntSlots_.clear();
            nativeValueVars_.clear(); nativeValueSlots_.clear();
            paramSlotVars_.clear(); paramNoEnvVars_.clear(); loopSlotVars_.clear(); loopSlotBareVars_.clear(); rootSlotVars_.clear();
            frameless_ = false;
            guardedIntVars_.clear(); guardedIntFlags_.clear();
            stringBuilderVars_.clear(); stringBuilderSlots_.clear();
            fastForStmts_.clear();
        }
    }
    code_.clear();temp_=0;label_=0;loops_.clear();scope_=0;nativeIntBindings_.clear();
    hoistedGuards_.clear();fastOkTemp_.clear();
    const int id=found->second;
    const std::string functionName = fnName(id) + (emitIntegerSpecialization_ ? "_int" : "");
    code_="function l "+functionName+"(l %captured, l %argc, l %argv) {\n@start\n";
    fnMark_ = temp();
    emit(fnMark_ + " =l call $p_mark()");
    fnReturnType_ = fn.hasReturnTypeAnn ? fn.returnTypeAnn.str() : "";
    armFlow_ = fn.tryArm;
    std::string env=temp();
    if ((program_.scriptMode && fn.name == "main") || frameless_) emit(env + " =l copy %captured");
    else emit(env+" =l call $p_env_new(l %captured)");
    directCallGlobalEnv_ = temp();
    {
        /* The root environment is only needed as the captured environment
           for direct calls to stable top-level functions. Skip the walk
           when the body contains no such call (over-approximated scan). */
        bool usesDirectCall = false;
        std::function<void(const Expr&)> scanDirectExpr;
        std::function<void(const Stmt&)> scanDirectStmt;
        scanDirectExpr = [&](const Expr& e) {
            if (usesDirectCall) return;
            if (e.kind == ExprKind::Call && !e.a && stableDirectFunctions_.count(e.name)) { usesDirectCall = true; return; }
            if (e.function) return; /* nested closures compute their own */
            if (e.a) scanDirectExpr(*e.a);
            if (e.b) scanDirectExpr(*e.b);
            for (const auto& arg : e.args) if (arg) scanDirectExpr(*arg);
            for (const auto& part : e.strParts) if (part.expr) scanDirectExpr(*part.expr);
            for (const auto& clause : e.comprehension) {
                if (clause.iterable) scanDirectExpr(*clause.iterable);
                for (const auto& filter : clause.filters) if (filter) scanDirectExpr(*filter);
            }
        };
        scanDirectStmt = [&](const Stmt& s) {
            if (usesDirectCall) return;
            if (s.expr) scanDirectExpr(*s.expr);
            if (s.expr2) scanDirectExpr(*s.expr2);
            if (s.target) scanDirectExpr(*s.target);
            for (const auto& sub : s.body) scanDirectStmt(*sub);
            for (const auto& sub : s.elseBody) scanDirectStmt(*sub);
            for (const auto& sub : s.finallyBody) scanDirectStmt(*sub);
        };
        for (const auto& s : fn.body) scanDirectStmt(*s);
        if (usesDirectCall) emit(directCallGlobalEnv_ + " =l call $p_env_root(l %captured)");
        else emit(directCallGlobalEnv_ + " =l copy %captured");
    }
    std::map<std::string, std::string> paramValues;
    std::map<size_t, std::string> defaultSlots;
    for (size_t i=0;i<fn.params.size();++i) if (fn.params[i].defaultExpr) { std::string slot=temp(); emit(slot+" =l alloc8 8"); defaultSlots[i]=slot; }
    for(size_t i=0;i<fn.params.size();++i){
        std::string value=temp();
        if (fn.params[i].defaultExpr) {
            std::string provided=label("param_provided"), missing=label("param_default"), join=label("param_join"), present=temp(), arg=temp(), def, slot=defaultSlots.at(i);
            emit(present+" =l csgtl %argc, "+std::to_string(i));
            emit("jnz "+present+", @"+provided+", @"+missing);
            emitLabel(provided); emit(arg+" =l call $p_arg_raw(l %argv, l "+std::to_string(i)+", l %argc)"); emit("storel "+arg+", "+slot); emit("jmp @"+join);
            emitLabel(missing); def=expr(*fn.params[i].defaultExpr,env); emit("storel "+def+", "+slot); emit("jmp @"+join);
            emitLabel(join); emit(value+" =l loadl "+slot);
        } else emit(value+" =l call $p_arg_raw(l %argv, l "+std::to_string(i)+", l %argc)");
        paramValues[fn.params[i].name]=value;
        if (paramNoEnvVars_.count(fn.params[i].name)) {
            /* Never-assigned slotted parameter: root the argument value on
               the resource stack for this frame instead of allocating a
               binding cell + entry (released by p_exit / exception unwind). */
            std::string owned=temp();
            emit(owned+" =l call $p_own_borrowed(l "+value+")");
        } else {
            emit("call $p_env_define_param_static(l "+env+", l "+dataString(fn.params[i].name)+", l "+value+", l "+(fn.params[i].byReference?"1":"0")+")");
        }
        if(fn.params[i].hasTypeAnn)emit("call $p_check_type(l "+value+", l "+dataString(fn.params[i].typeAnn.str())+")");
        if (fn.params[i].isConst && !fn.params[i].byReference) emit("call $p_freeze(l " + value + ")");
    }
    for (const auto& name : nativeIntVars_) { std::string slot=temp();emit(slot+" =l alloc8 8");nativeIntSlots_[name]=slot; }
    for (const auto& param : fn.params) {
        if (!emitIntegerSpecialization_ && !isIntAnn(param.typeAnn)) continue;
        auto slot = nativeIntSlots_.find(param.name);
        if (slot == nativeIntSlots_.end()) continue;
        std::string raw = temp(); emit(raw + " =l call $p_as_int(l " + paramValues.at(param.name) + ")");
        emit("storel " + raw + ", " + slot->second);
    }
    for (const auto& name : guardedIntVars_) {
        std::string slot=temp(), flag=temp(), zero=temp();
        emit(slot+" =l alloc8 8"); nativeIntSlots_[name]=slot;
        emit(flag+" =l alloc8 8"); emit(zero+" =l copy 0"); emit("storel "+zero+", "+flag);
        guardedIntFlags_[name]=flag;
    }
    for (const Stmt* loop : fastForStmts_) {
        if (loop->name.empty() || !loop->name2.empty() || fastLoopValueSlots_.count(loop->name)) continue;
        std::string slot = temp(), nil = temp();
        emit(slot + " =l alloc8 8"); emit(nil + " =l call $p_nil()"); emit("storel " + nil + ", " + slot);
        fastLoopValueSlots_[loop->name] = slot;
    }
    {
        std::set<std::string> allSlotVars = nativeValueVars_;
        allSlotVars.insert(paramSlotVars_.begin(), paramSlotVars_.end());
        allSlotVars.insert(loopSlotVars_.begin(), loopSlotVars_.end());
        allSlotVars.insert(rootSlotVars_.begin(), rootSlotVars_.end());
        for (const auto& name : allSlotVars) {
            std::string slot=temp();
            emit(slot+" =l alloc8 8");
            if (!paramSlotVars_.count(name)) {
                /* Parameter slots are overwritten with the argument value
                   immediately below, before any read. */
                std::string nil=temp();
                emit(nil+" =l call $p_nil()"); emit("storel "+nil+", "+slot);
            }
            nativeValueSlots_[name]=slot;
        }
        /* Slotted parameters start from the argument value; the environment
           cell defined above still owns/retains it for the frame's lifetime. */
        for (const auto& param : fn.params) {
            auto slot = nativeValueSlots_.find(param.name);
            if (slot == nativeValueSlots_.end()) continue;
            emit("storel " + paramValues.at(param.name) + ", " + slot->second);
        }
    }
    for (const auto& name : stringBuilderVars_) {
        std::string slot=temp(); emit(slot+" =l alloc8 8"); stringBuilderSlots_[name]=slot;
    }
    if(fn.variadic){std::string rest=temp(),slot=temp();emit(rest+" =l call $p_list()");emit(slot+" =l alloc8 8");std::string start=temp();emit(start+" =l copy "+std::to_string(fn.params.size()));emit("storel "+start+", "+slot);std::string cond=label("vararg_cond"),bodyLabel=label("vararg_body"),end=label("vararg_end");emit("jmp @"+cond);emitLabel(cond);std::string i=temp(),cmp=temp();emit(i+" =l loadl "+slot);emit(cmp+" =l csltl "+i+", %argc");emit("jnz "+cmp+", @"+bodyLabel+", @"+end);emitLabel(bodyLabel);std::string value=temp();emit(value+" =l call $p_arg_raw(l %argv, l "+i+", l %argc)");emit("call $p_list_add(l "+rest+", l "+value+")");std::string next=temp();emit(next+" =l add "+i+", 1");emit("storel "+next+", "+slot);emit("jmp @"+cond);emitLabel(end);emit("call $p_env_define_static(l "+env+", l "+dataString("...") + ", l "+rest+")");}
    block(fn.body,env);emitLabel("exit");releaseStringBuilders();{std::string nilv=temp(),res=temp();emit(nilv+" =l call $p_nil()");if (!armFlow_ && !fnReturnType_.empty()) emitTypeCheck(nilv, fnReturnType_);emit(res+" =l call $p_exit(l "+nilv+", l "+fnMark_+")");emit("ret "+res);}code_+="}\n\n";return code_;
}

void DynamicCodegen::setModuleMode(const std::string& symPrefix, const std::map<std::string, std::string>& importKeys, bool emitMain, const std::string& entryKey) {
    symPrefix_ = symPrefix;
    moduleMode_ = true;
    emitMain_ = emitMain;
    entryKey_ = entryKey;
    importKeys_ = importKeys;
}

std::string DynamicCodegen::emitProgram() {
    functionIds_.clear();functions_.clear();strings_.clear();data_.clear();stringCounter_=0;icCounter_=0;collectFunctions();prepareInlineIntFunctions();
    exportedNames_.clear(); importedNames_.clear();
    for (const auto& fn : program_.funcs) {
        if (fn.isExport && !fn.extension) exportedNames_.insert(fn.name);
        if (fn.name != "main") continue;
        for (const auto& stmt : fn.body) {
            if (stmt->isExport) {
                if (stmt->kind == StmtKind::Assign && stmt->target && stmt->target->kind == ExprKind::Ident)
                    exportedNames_.insert(stmt->target->name);
                else if (stmt->kind == StmtKind::Destructure)
                    for (const auto& n : stmt->names) if (n != "_") exportedNames_.insert(n);
            }
            if (stmt->kind == StmtKind::Import && !stmt->reexport) {
                if (!stmt->modLocal.empty()) importedNames_.insert(stmt->modLocal);
                for (const auto& pr : stmt->modNames) importedNames_.insert(pr.second);
            }
        }
    }
    /* Direct calls pass the root environment as the captured env, which is
       only valid when every top-level function lives in the single global
       env. Module functions capture their module env instead, so module
       mode keeps the generic p_call dispatch (and no int inlining). */
    if (moduleMode_) inlineIntFunctions_.clear();
    integerSpecializations_.clear();
    std::set<std::string> globalNames = {"print", "puts", "range", "len", "str", "int", "float", "push", "pop", "type", "globals"};
    bool hasDynamicGlobals = false;
    for (const auto& fn : program_.funcs) {
        globalNames.insert(fn.name);
        hasDynamicGlobals |= containsDynamicGlobalsInStmts(fn.body);
    }
    for (const auto& n : exportedNames_) globalNames.insert(n);
    for (const auto& n : importedNames_) globalNames.insert(n);
    if (program_.scriptMode) {
        std::function<void(const std::vector<StmtPtr>&)> collectGlobals = [&](const std::vector<StmtPtr>& stmts) {
            for (const auto& stmt : stmts) {
                if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                    stmt->target && stmt->target->kind == ExprKind::Ident)
                    globalNames.insert(stmt->target->name);
                if (stmt->kind == StmtKind::For) {
                    globalNames.insert(stmt->name);
                    if (!stmt->name2.empty()) globalNames.insert(stmt->name2);
                }
                for (const auto& name : stmt->names) globalNames.insert(name);
                collectGlobals(stmt->body);
                collectGlobals(stmt->elseBody);
            }
        };
        for (const auto& fn : program_.funcs)
            if (fn.name == "main") collectGlobals(fn.body);
    }
    stableDirectFunctions_.clear();
    if (!hasDynamicGlobals && !moduleMode_) {
        std::set<std::string> rebound;
        std::function<void(const std::vector<StmtPtr>&)> collectRebound = [&](const std::vector<StmtPtr>& stmts) {
            for (const auto& stmt : stmts) {
                if ((stmt->kind == StmtKind::Assign || stmt->kind == StmtKind::CompoundAssign) &&
                    stmt->target && stmt->target->kind == ExprKind::Ident) rebound.insert(stmt->target->name);
                if (stmt->kind == StmtKind::For) { rebound.insert(stmt->name); if (!stmt->name2.empty()) rebound.insert(stmt->name2); }
                for (const auto& name : stmt->names) rebound.insert(name);
                if (stmt->kind == StmtKind::Try && !stmt->catchName.empty()) rebound.insert(stmt->catchName);
                collectRebound(stmt->body); collectRebound(stmt->elseBody); collectRebound(stmt->finallyBody);
            }
        };
        for (const auto* fn : functions_) collectRebound(fn->body);
        for (const auto& fn : program_.funcs) if (!fn.extension && !fn.variadic && !rebound.count(fn.name)) {
            bool supported = true;
            for (const auto& param : fn.params) if (param.byReference) supported = false;
            if (supported) stableDirectFunctions_.insert(fn.name);
        }
    }
    for (const auto* fn : functions_)
        if (isIntegerSpecializable(*fn, globalNames, hasDynamicGlobals)) integerSpecializations_.insert(fn);
    // Opt-in (PISKRA_OPT_NATIVEINT): also unbox the script entry's integer locals and
    // exercise the existing int-container fast paths (p_index_add, p_index_is_nil,
    // p_list_push_int, ...). The per-variable discoverNativeIntLocals analysis keeps
    // this safe by only unboxing provably-integer locals and erring toward boxing.
    if (std::getenv("PISKRA_OPT_NATIVEINT")) {
        for (const auto& fn : program_.funcs)
            if (fn.name == "main") integerSpecializations_.insert(&fn);
    }
    std::string body;
    for(size_t fi = 0; fi < functions_.size(); ++fi) {
        const FuncDef* fn = functions_[fi];
        emitIntegerSpecialization_ = false;
        body += emitFunction(*fn);
        if (integerSpecializations_.count(fn)) {
            emitIntegerSpecialization_ = true;
            body += emitFunction(*fn);
        }
    }
    emitIntegerSpecialization_ = false;
    for (const auto* fn : integerSpecializations_) {
        const int id = functionIds_.at(fn);
        body += "function l " + dispatchName(id) + "(l %captured, l %argc, l %argv) {\n@start\n";
        for (size_t i = 0; i < fn->params.size(); ++i) {
            body += "\t%arg" + std::to_string(i) + " =l call $p_arg_raw(l %argv, l " + std::to_string(i) + ", l %argc)\n";
            body += "\t%isint" + std::to_string(i) + " =l call $p_is_int(l %arg" + std::to_string(i) + ")\n";
            body += "\tjnz %isint" + std::to_string(i) + ", @check" + std::to_string(i + 1) + ", @dynamic\n";
            body += "@check" + std::to_string(i + 1) + "\n";
        }
        body += "\t%fast =l call " + fnName(id) + "_int(l %captured, l %argc, l %argv)\n";
        body += "\tret %fast\n@dynamic\n";
        body += "\t%slow =l call " + fnName(id) + "(l %captured, l %argc, l %argv)\n";
        body += "\tret %slow\n}\n\n";
    }
    if (moduleMode_) {
        /* Module init wrapper: define this module's named functions into
           the captured (module) environment, then run the script body
           (the "main" FuncDef, frameless with env = module env). Exported
           functions land in the pre-created shared cells via
           p_env_define_static's set-existing-cell semantics. */
        code_.clear();temp_=0;
        code_="export function l $piskra_modinit_" + symPrefix_ + "(l %captured, l %argc, l %argv) {\n@start\n";
        std::string modMark=temp();
        emit(modMark+" =l call $p_mark()");
        for(const auto& fn:program_.funcs){int id=functionIds_[&fn];const std::string callTarget=integerSpecializations_.count(&fn)?dispatchName(id):fnName(id);std::string closure=temp();emit(closure+" =l call $p_function(l "+callTarget+", l %captured, l "+dataString(referenceFlags(fn))+", l "+std::to_string(fn.params.size())+", l 1, l "+std::to_string(fn.isAsync ? 1 : (fn.isThread ? 2 : 0)) + ")");emit("call $p_function_signature(l "+closure+", l "+dataString(functionSignature(fn))+")");if(fn.extension)emit("call $p_extension_register(l "+dataString(fn.name)+", l "+closure+")");else emit("call $p_env_define_static(l %captured, l "+dataString(fn.name)+", l "+closure+")");}
        const FuncDef* mainFn=nullptr;
        for(const auto& fn:program_.funcs) if(fn.name=="main") mainFn=&fn;
        std::string modResult=temp(), modDone=temp();
        if(mainFn){int mid=functionIds_[mainFn];const std::string mtarget=integerSpecializations_.count(mainFn)?dispatchName(mid):fnName(mid);std::string mainClosure=temp();emit(mainClosure+" =l call $p_function(l "+mtarget+", l %captured, l "+dataString(referenceFlags(*mainFn))+", l "+std::to_string(mainFn->params.size())+", l 1, l "+std::to_string(mainFn->isAsync ? 1 : (mainFn->isThread ? 2 : 0)) + ")");emit("call $p_function_signature(l "+mainClosure+", l "+dataString(functionSignature(*mainFn))+")");emit(modResult+" =l call $p_call(l "+mainClosure+", l 0, l 0)");}
        else emit(modResult+" =l call $p_nil()");
        emit(modDone+" =l call $p_exit(l "+modResult+", l "+modMark+")");
        emit("ret "+modDone);
        code_+="}\n";
        std::string extra=code_;
        if(emitMain_){
            code_.clear();temp_=0;
            code_="export function w $main(w %argc, l %argv) {\n@start\n";
            emit("call $p_init()");emit("call $p_set_argv(w %argc, l %argv)");std::string global=temp();emit(global+" =l call $p_env_new(l 0)");emit("call $p_install_builtins(l "+global+")");
            emit("call $piskra_modules_register()");
            std::string runResult=temp(),exitCode=temp();
            emit(runResult+" =l call $p_module_run(l "+dataString(entryKey_)+")");
            emit(exitCode+" =l call $p_as_int(l "+runResult+")");
            emit("ret "+exitCode);
            code_+="}\n";
            extra+=code_;
        }
        return data_+"\n"+body+extra;
    }
    code_.clear();temp_=0;
    code_="export function w $main(w %argc, l %argv) {\n@start\n";
    emit("call $p_init()");emit("call $p_set_argv(w %argc, l %argv)");std::string global=temp();emit(global+" =l call $p_env_new(l 0)");emit("call $p_install_builtins(l "+global+")");
    for(const auto& fn:program_.funcs){int id=functionIds_[&fn];const std::string callTarget=integerSpecializations_.count(&fn)?"$piskra_dispatch_"+std::to_string(id):"$piskra_fn_"+std::to_string(id);std::string closure=temp();emit(closure+" =l call $p_function(l "+callTarget+", l "+global+", l "+dataString(referenceFlags(fn))+", l "+std::to_string(fn.params.size())+", l 1, l "+std::to_string(fn.isAsync ? 1 : (fn.isThread ? 2 : 0)) + ")");emit("call $p_function_signature(l "+closure+", l "+dataString(functionSignature(fn))+")");if(fn.extension)emit("call $p_extension_register(l "+dataString(fn.name)+", l "+closure+")");else emit("call $p_env_define_static(l "+global+", l "+dataString(fn.name)+", l "+closure+")");}
    std::string mainfn=temp(),result=temp();emit(mainfn+" =l call $p_env_get(l "+global+", l "+dataString("main")+")");emit(result+" =l call $p_call_top(l "+mainfn+", l 0, l 0)");std::string exit=temp();emit(exit+" =l call $p_as_int(l "+result+")");emit("ret "+exit);code_+="}\n";
    return data_+"\n"+body+code_;
}
}

