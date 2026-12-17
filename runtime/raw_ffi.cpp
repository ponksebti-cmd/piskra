// raw.ffi — call C functions by name/signature and pass Piskra functions
// as C callbacks. Powered by libffi, loaded with dlopen at first use (no
// link-time dependency and no ffi.h required: declarations here are
// minimal and ABI-opaque, and the ffi_abi enum is probed at runtime).
//
// Signatures look like "i32(i32)", "L(p)", "v(p,L,L,p)", "i(p, ...)".
// Types: void bool i8 u8 i16 u16 i32 u32 i64 u64 f32 f64 ptr str, plus the
// one-letter forms v b c C h H i I l L q Q f d p s (l/L follow C long).
//   ptr : a raw address (integer), a string (temporary copy), or nil
//   str : a Piskra string (temporary NUL-terminated copy), an integer
//         address passed through, or nil
// Temporary string copies live until the call returns; a C function that
// retains them needs memory.allocStr() instead. Structs are passed by
// pointer to raw.memory blocks (by-value struct returns are unsupported).
// Variadic ('...'): extra args are typed by value (int->i64, float->f64,
// string->str, bool->i32, nil->ptr).
// Callback exceptions never unwind through C frames: they are recorded
// and re-raised after the FFI call returns.

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if RAW_WINDOWS
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

using rawi::deref;

// ---------------- libffi (opaque, dlopen'ed) ----------------

struct ffi_type_t;
typedef ffi_type_t *ffi_type_p;
struct ffi_cif_storage {
    alignas(16) unsigned char bytes[1024];
};

typedef int (*prep_cif_fn)(void *cif, int abi, unsigned nargs, ffi_type_p rtype, ffi_type_p *atypes);
typedef int (*prep_cif_var_fn)(void *cif, int abi, unsigned nfixed, unsigned ntotal, ffi_type_p rtype, ffi_type_p *atypes);
typedef void (*ffi_call_fn)(void *cif, void *fn, void *rvalue, void **avalues);
typedef void *(*closure_alloc_fn)(size_t size, void **code);
typedef int (*prep_closure_loc_fn)(void *closure, void *cif, void *fun, void *user_data, void *code);
typedef void (*closure_free_fn)(void *closure);

struct Libffi {
    bool tried = false;
    bool ok = false;
    std::string err;
    prep_cif_fn prep_cif = nullptr;
    prep_cif_var_fn prep_cif_var = nullptr;
    ffi_call_fn call = nullptr;
    closure_alloc_fn closure_alloc = nullptr;
    prep_closure_loc_fn prep_closure_loc = nullptr;
    closure_free_fn closure_free = nullptr;
    ffi_type_p t_void = nullptr, t_bool = nullptr, t_i8 = nullptr, t_u8 = nullptr;
    ffi_type_p t_i16 = nullptr, t_u16 = nullptr, t_i32 = nullptr, t_u32 = nullptr;
    ffi_type_p t_i64 = nullptr, t_u64 = nullptr, t_f32 = nullptr, t_f64 = nullptr, t_ptr = nullptr;
    int abi = -1;
};

Libffi g_ffi;
std::mutex g_ffiMutex;

void *osDlopen(const char *name) {
#if RAW_WINDOWS
    return (void *)LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}

void *osDlsym(void *h, const char *name) {
#if RAW_WINDOWS
    return (void *)GetProcAddress((HMODULE)h, name);
#else
    return dlsym(h, name);
#endif
}

void osDlclose(void *h) {
#if RAW_WINDOWS
    FreeLibrary((HMODULE)h);
#else
    dlclose(h);
#endif
}

std::string osDlerror() {
#if RAW_WINDOWS
    return "library not found";
#else
    const char *e = dlerror();
    return e ? e : "unknown error";
#endif
}

template <typename T>
bool resolveSym(void *h, const char *name, T &out) {
    void *p = osDlsym(h, name);
    if (!p) return false;
    out = (T)p;
    return true;
}

int probeAbi() {
#if defined(__x86_64__) && !RAW_WINDOWS
    static const int cand[] = {1, 0, 2, 3, 4}; // FFI_UNIX64 first
#elif RAW_WINDOWS && (defined(__x86_64__) || defined(_M_X64))
    static const int cand[] = {2, 1, 3, 4, 0}; // FFI_WIN64 first
#elif defined(__aarch64__)
    static const int cand[] = {0};
#else
    static const int cand[] = {0, 1, 2, 3};
#endif
    ffi_cif_storage cif;
    for (int abi : cand) {
        std::memset(&cif, 0, sizeof(cif));
        if (g_ffi.prep_cif(&cif, abi, 0, g_ffi.t_void, nullptr) == 0) return abi;
    }
    return -1;
}

bool ensureFfi(std::string &errOut) {
    std::lock_guard<std::mutex> lock(g_ffiMutex);
    if (g_ffi.tried) {
        errOut = g_ffi.err;
        return g_ffi.ok;
    }
    g_ffi.tried = true;
#if RAW_WINDOWS
    static const char *names[] = {"libffi-8.dll", "libffi.dll", "libffi-7.dll"};
#elif defined(__APPLE__)
    static const char *names[] = {"/usr/lib/libffi.dylib", "libffi.dylib",
                                  "/opt/homebrew/lib/libffi.dylib", "/usr/local/lib/libffi.dylib"};
#else
    static const char *names[] = {"libffi.so.8", "libffi.so.7", "libffi.so.6", "libffi.so"};
#endif
    void *h = nullptr;
    std::string lastErr;
    for (const char *name : names) {
        h = osDlopen(name);
        if (h) break;
        lastErr = osDlerror();
    }
    if (!h) {
        g_ffi.err = "could not load libffi (" + lastErr + ")";
        errOut = g_ffi.err;
        return false;
    }
    bool good = true;
    good = resolveSym(h, "ffi_prep_cif", g_ffi.prep_cif) && good;
    good = resolveSym(h, "ffi_prep_cif_var", g_ffi.prep_cif_var) && good;
    good = resolveSym(h, "ffi_call", g_ffi.call) && good;
    good = resolveSym(h, "ffi_closure_alloc", g_ffi.closure_alloc) && good;
    good = resolveSym(h, "ffi_prep_closure_loc", g_ffi.prep_closure_loc) && good;
    good = resolveSym(h, "ffi_closure_free", g_ffi.closure_free) && good;
    good = resolveSym(h, "ffi_type_void", g_ffi.t_void) && good;
    good = resolveSym(h, "ffi_type_sint8", g_ffi.t_bool) && good;
    good = resolveSym(h, "ffi_type_sint8", g_ffi.t_i8) && good;
    good = resolveSym(h, "ffi_type_uint8", g_ffi.t_u8) && good;
    good = resolveSym(h, "ffi_type_sint16", g_ffi.t_i16) && good;
    good = resolveSym(h, "ffi_type_uint16", g_ffi.t_u16) && good;
    good = resolveSym(h, "ffi_type_sint32", g_ffi.t_i32) && good;
    good = resolveSym(h, "ffi_type_uint32", g_ffi.t_u32) && good;
    good = resolveSym(h, "ffi_type_sint64", g_ffi.t_i64) && good;
    good = resolveSym(h, "ffi_type_uint64", g_ffi.t_u64) && good;
    good = resolveSym(h, "ffi_type_float", g_ffi.t_f32) && good;
    good = resolveSym(h, "ffi_type_double", g_ffi.t_f64) && good;
    good = resolveSym(h, "ffi_type_pointer", g_ffi.t_ptr) && good;
    if (!good) {
        g_ffi.err = "libffi is missing required symbols (too old?)";
        errOut = g_ffi.err;
        return false;
    }
    g_ffi.abi = probeAbi();
    if (g_ffi.abi < 0) {
        g_ffi.err = "no usable ffi_abi found";
        errOut = g_ffi.err;
        return false;
    }
    g_ffi.ok = true;
    return true;
}

void requireFfi(const char *who) {
    std::string err;
    if (!ensureFfi(err))
        rawi::fail(P_ERR_IO, (std::string("raw.ffi.") + who + ": libffi not available: " + err).c_str());
}

int captureErrno() {
#if RAW_WINDOWS
    return (int)WSAGetLastError();
#else
    return errno;
#endif
}

thread_local int g_lastErrno = 0;
thread_local std::string g_pendingCallbackError;

// ---------------- signatures ----------------

enum ArgKind { AK_VOID = 0, AK_BOOL, AK_I8, AK_U8, AK_I16, AK_U16, AK_I32, AK_U32, AK_I64, AK_U64, AK_F32, AK_F64, AK_PTR, AK_STR };

ffi_type_p typeFor(int kind) {
    switch (kind) {
        case AK_VOID: return g_ffi.t_void;
        case AK_BOOL: return g_ffi.t_bool;
        case AK_I8: return g_ffi.t_i8;
        case AK_U8: return g_ffi.t_u8;
        case AK_I16: return g_ffi.t_i16;
        case AK_U16: return g_ffi.t_u16;
        case AK_I32: return g_ffi.t_i32;
        case AK_U32: return g_ffi.t_u32;
        case AK_I64: return g_ffi.t_i64;
        case AK_U64: return g_ffi.t_u64;
        case AK_F32: return g_ffi.t_f32;
        case AK_F64: return g_ffi.t_f64;
        default: return g_ffi.t_ptr;
    }
}

size_t sizeFor(int kind) {
    switch (kind) {
        case AK_BOOL: case AK_I8: case AK_U8: return 1;
        case AK_I16: case AK_U16: return 2;
        case AK_I32: case AK_U32: case AK_F32: return 4;
        case AK_VOID: return 0;
        default: return 8;
    }
}

struct ParsedSig {
    int ret = AK_VOID;
    std::vector<int> args;
    bool variadic = false;
};

bool matchType(const std::string &s, size_t &pos, int &kind) {
    struct Named { const char *name; int kind; };
    static const Named named[] = {
        {"void", AK_VOID}, {"bool", AK_BOOL},
        {"i64", AK_I64}, {"u64", AK_U64}, {"i32", AK_I32}, {"u32", AK_U32},
        {"i16", AK_I16}, {"u16", AK_U16}, {"i8", AK_I8}, {"u8", AK_U8},
        {"f32", AK_F32}, {"f64", AK_F64}, {"ptr", AK_PTR}, {"str", AK_STR},
    };
    for (const Named &n : named) {
        size_t len = std::strlen(n.name);
        if (s.compare(pos, len, n.name) == 0) {
            kind = n.kind;
            pos += len;
            return true;
        }
    }
    if (pos >= s.size()) return false;
    char c = s[pos];
    switch (c) {
        case 'v': kind = AK_VOID; break;
        case 'b': kind = AK_BOOL; break;
        case 'c': kind = AK_I8; break;
        case 'C': kind = AK_U8; break;
        case 'h': kind = AK_I16; break;
        case 'H': kind = AK_U16; break;
        case 'i': kind = AK_I32; break;
        case 'I': kind = AK_U32; break;
        case 'l': kind = sizeof(int64_t) == 8 ? AK_I64 : AK_I32; break;
        case 'L': kind = sizeof(int64_t) == 8 ? AK_U64 : AK_U32; break;
        case 'q': kind = AK_I64; break;
        case 'Q': kind = AK_U64; break;
        case 'f': kind = AK_F32; break;
        case 'd': kind = AK_F64; break;
        case 'p': kind = AK_PTR; break;
        case 's': kind = AK_STR; break;
        default: return false;
    }
    pos++;
    return true;
}

void skipWs(const std::string &s, size_t &pos) {
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) pos++;
}

bool parseSig(const std::string &text, ParsedSig &out, std::string &err) {
    size_t pos = 0;
    skipWs(text, pos);
    int ret;
    if (!matchType(text, pos, ret)) { err = "expected a return type"; return false; }
    out.ret = ret;
    skipWs(text, pos);
    if (pos >= text.size() || text[pos] != '(') { err = "expected '(' after return type"; return false; }
    pos++;
    skipWs(text, pos);
    if (pos < text.size() && text[pos] == ')') {
        pos++;
    } else {
        for (;;) {
            skipWs(text, pos);
            if (text.compare(pos, 3, "...") == 0) {
                out.variadic = true;
                pos += 3;
                skipWs(text, pos);
                if (pos >= text.size() || text[pos] != ')') { err = "expected ')' after '...'"; return false; }
                pos++;
                break;
            }
            int kind;
            if (!matchType(text, pos, kind)) { err = "expected an argument type"; return false; }
            if (kind == AK_VOID) {
                skipWs(text, pos);
                if (!out.args.empty() || pos >= text.size() || text[pos] != ')') {
                    err = "'void' is only allowed as the sole argument";
                    return false;
                }
                pos++;
                break;
            }
            out.args.push_back(kind);
            skipWs(text, pos);
            if (pos < text.size() && text[pos] == ',') { pos++; continue; }
            if (pos < text.size() && text[pos] == ')') { pos++; break; }
            err = "expected ',' or ')' in argument list";
            return false;
        }
    }
    skipWs(text, pos);
    if (pos != text.size()) { err = "trailing characters after signature"; return false; }
    return true;
}

std::mutex g_sigMutex;
std::unordered_map<std::string, std::shared_ptr<ParsedSig>> g_sigCache;

std::shared_ptr<ParsedSig> getSig(const std::string &text, std::string &err) {
    {
        std::lock_guard<std::mutex> lock(g_sigMutex);
        auto it = g_sigCache.find(text);
        if (it != g_sigCache.end()) return it->second;
    }
    auto sig = std::make_shared<ParsedSig>();
    if (!parseSig(text, *sig, err)) return nullptr;
    std::lock_guard<std::mutex> lock(g_sigMutex);
    auto it = g_sigCache.find(text);
    if (it != g_sigCache.end()) return it->second;
    g_sigCache[text] = sig;
    return sig;
}

// ---------------- value conversion ----------------

char *arenaCopy(PValue *v, std::vector<char *> &arena) {
    size_t len = (size_t)v->as.string.len;
    char *buf = (char *)std::malloc(len + 1);
    if (!buf) return nullptr;
    if (len) std::memcpy(buf, v->as.string.data, len);
    buf[len] = 0;
    arena.push_back(buf);
    return buf;
}

// Converts a Piskra value into C storage for `kind`. False = wrong type.
bool toStorage(PValue *value, int kind, unsigned char *dst, std::vector<char *> &arena) {
    PValue *v = deref(value);
    if (!v) return false;
    switch (kind) {
        case AK_VOID: return true;
        case AK_BOOL: {
            if (tagof(v) == V_BOOL) { unsigned char b = v->as.boolean ? 1 : 0; std::memcpy(dst, &b, 1); return true; }
            if (p_is_int(v)) { unsigned char b = p_as_int(v) != 0 ? 1 : 0; std::memcpy(dst, &b, 1); return true; }
            return false;
        }
        case AK_I8: case AK_U8: case AK_I16: case AK_U16:
        case AK_I32: case AK_U32: case AK_I64: case AK_U64: {
            long long iv;
            if (p_is_int(v)) iv = p_as_int(v);
            else if (tagof(v) == V_BOOL) iv = v->as.boolean ? 1 : 0;
            else return false;
            switch (kind) {
                case AK_I8: { int8_t x = (int8_t)iv; std::memcpy(dst, &x, 1); break; }
                case AK_U8: { uint8_t x = (uint8_t)iv; std::memcpy(dst, &x, 1); break; }
                case AK_I16: { int16_t x = (int16_t)iv; std::memcpy(dst, &x, 2); break; }
                case AK_U16: { uint16_t x = (uint16_t)iv; std::memcpy(dst, &x, 2); break; }
                case AK_I32: { int32_t x = (int32_t)iv; std::memcpy(dst, &x, 4); break; }
                case AK_U32: { uint32_t x = (uint32_t)iv; std::memcpy(dst, &x, 4); break; }
                case AK_I64: { int64_t x = (int64_t)iv; std::memcpy(dst, &x, 8); break; }
                default: { uint64_t x = (uint64_t)iv; std::memcpy(dst, &x, 8); break; }
            }
            return true;
        }
        case AK_F32: case AK_F64: {
            double d;
            if (p_is_int(v)) d = (double)p_as_int(v);
            else if (tagof(v) == V_FLOAT) d = v->as.real;
            else return false;
            if (kind == AK_F32) { float f = (float)d; std::memcpy(dst, &f, 4); }
            else std::memcpy(dst, &d, 8);
            return true;
        }
        case AK_PTR: {
            intptr_t p = 0;
            if (p_is_int(v)) p = (intptr_t)p_as_int(v);
            else if (tagof(v) == V_NIL) p = 0;
            else if (tagof(v) == V_STRING) {
                char *copy = arenaCopy(v, arena);
                if (!copy) return false;
                p = (intptr_t)copy;
            } else return false;
            std::memcpy(dst, &p, sizeof(p));
            return true;
        }
        case AK_STR: {
            intptr_t p = 0;
            if (tagof(v) == V_STRING) {
                char *copy = arenaCopy(v, arena);
                if (!copy) return false;
                p = (intptr_t)copy;
            } else if (p_is_int(v)) p = (intptr_t)p_as_int(v);
            else if (tagof(v) == V_NIL) p = 0;
            else return false;
            std::memcpy(dst, &p, sizeof(p));
            return true;
        }
        default: return false;
    }
}

// Converts C storage into a fresh Piskra value (registered, owned).
PValue *fromStorage(const void *src, int kind) {
    switch (kind) {
        case AK_VOID: return p_nil();
        case AK_BOOL: { unsigned char b; std::memcpy(&b, src, 1); return p_bool(b != 0 ? 1 : 0); }
        case AK_I8: { int8_t x; std::memcpy(&x, src, 1); return p_int((long long)x); }
        case AK_U8: { uint8_t x; std::memcpy(&x, src, 1); return p_int((long long)x); }
        case AK_I16: { int16_t x; std::memcpy(&x, src, 2); return p_int((long long)x); }
        case AK_U16: { uint16_t x; std::memcpy(&x, src, 2); return p_int((long long)x); }
        case AK_I32: { int32_t x; std::memcpy(&x, src, 4); return p_int((long long)x); }
        case AK_U32: { uint32_t x; std::memcpy(&x, src, 4); return p_int((long long)x); }
        case AK_I64: { int64_t x; std::memcpy(&x, src, 8); return p_int((long long)x); }
        case AK_U64: { uint64_t x; std::memcpy(&x, src, 8); return p_int((long long)x); } // wraps to bit pattern
        case AK_F32: { float f; std::memcpy(&f, src, 4); return p_float((double)f); }
        case AK_F64: { double d; std::memcpy(&d, src, 8); return p_float(d); }
        case AK_PTR: { intptr_t p; std::memcpy(&p, src, sizeof(p)); return p_int((long long)p); }
        case AK_STR: {
            const char *s;
            std::memcpy(&s, src, sizeof(s));
            return s ? p_string(s) : p_nil();
        }
        default: return p_nil();
    }
}

int inferVariadic(PValue *value) {
    PValue *v = deref(value);
    if (!v) return -1;
    switch (tagof(v)) {
        case V_INT: return AK_I64;
        case V_FLOAT: return AK_F64;
        case V_STRING: return AK_STR;
        case V_BOOL: return AK_I32;
        case V_NIL: return AK_PTR;
        default: return -1;
    }
}

void freeArena(std::vector<char *> &arena) {
    for (char *p : arena) std::free(p);
    arena.clear();
}

PValue *invokeCall(long long addr, const std::string &sigText, const char *who, PValue **a, int64_t n) {
    requireFfi(who);
    std::string perr;
    auto sig = getSig(sigText, perr);
    if (!sig)
        rawi::fail(P_ERR_TYPE, (std::string("raw.ffi.") + who + ": bad signature: " + perr).c_str());
    int64_t fixed = (int64_t)sig->args.size();
    if (sig->variadic ? (n < fixed) : (n != fixed))
        rawi::fail(P_ERR_TYPE, (std::string("raw.ffi.") + who + ": wrong number of arguments for signature").c_str());

    struct Slot { std::vector<unsigned char> bytes; };
    std::vector<std::unique_ptr<Slot>> slots;
    std::vector<char *> arena;
    std::vector<ffi_type_p> atypes;
    std::vector<void *> avals;
    for (int64_t i = 0; i < n; i++) {
        int kind = i < fixed ? sig->args[(size_t)i] : inferVariadic(a[i]);
        if (kind < 0) {
            freeArena(arena);
            char msg[200];
            std::snprintf(msg, sizeof msg, "raw.ffi.%s: variadic argument %lld has no C type", who, (long long)(i + 1));
            rawi::fail(P_ERR_TYPE, msg);
        }
        auto slot = std::make_unique<Slot>();
        slot->bytes.assign(sizeFor(kind), 0);
        if (!toStorage(a[i], kind, slot->bytes.data(), arena)) {
            freeArena(arena);
            char msg[200];
            std::snprintf(msg, sizeof msg, "raw.ffi.%s: argument %lld has the wrong type", who, (long long)(i + 1));
            rawi::fail(P_ERR_TYPE, msg);
        }
        atypes.push_back(typeFor(kind));
        avals.push_back(slot->bytes.data());
        slots.push_back(std::move(slot));
    }

    ffi_cif_storage cif;
    std::memset(&cif, 0, sizeof(cif));
    int st;
    if (sig->variadic)
        st = g_ffi.prep_cif_var(&cif, g_ffi.abi, (unsigned)fixed, (unsigned)n, typeFor(sig->ret), atypes.data());
    else
        st = g_ffi.prep_cif(&cif, g_ffi.abi, (unsigned)n, typeFor(sig->ret), atypes.data());
    if (st != 0) {
        freeArena(arena);
        char msg[200];
        std::snprintf(msg, sizeof msg, "raw.ffi.%s: ffi_prep failed (status %d)", who, st);
        rawi::fail(P_ERR_TYPE, msg);
    }
    std::vector<unsigned char> rbuf(sizeFor(sig->ret) ? sizeFor(sig->ret) : sizeof(void *), 0);
    g_ffi.call(&cif, (void *)(intptr_t)addr, rbuf.data(), avals.empty() ? nullptr : avals.data());
    g_lastErrno = captureErrno();
    freeArena(arena);
    if (!g_pendingCallbackError.empty()) {
        std::string m = g_pendingCallbackError;
        g_pendingCallbackError.clear();
        rawi::fail(P_ERR_USER, (std::string("raw.ffi.") + who + ": error in callback: " + m).c_str());
    }
    return fromStorage(rbuf.data(), sig->ret);
}

// ---------------- callbacks ----------------

PValue *bi_cbInvoke(PEnv *env, int64_t, PValue **) {
    PValue *target = p_env_get(env, "target");
    PValue *nv = p_env_get(env, "nargs");
    int64_t nargs = 0;
    PValue *nd = deref(nv);
    if (nd && p_is_int(nd)) nargs = (int64_t)p_as_int(nd);
    PValue **argv = (PValue **)std::malloc(sizeof(PValue *) * (size_t)(nargs > 0 ? nargs : 1));
    char nm[24];
    for (int64_t i = 0; i < nargs; i++) {
        std::snprintf(nm, sizeof nm, "a%lld", (long long)i);
        argv[i] = p_env_get(env, nm);
    }
    PValue *result = p_call(target, nargs, argv);
    std::free(argv);
    return result;
}

std::string errorMessageOf(PValue *err) {
    PValue *d = deref(err);
    if (d && tagof(d) == V_MAP) {
        int64_t mark = p_mark();
        PValue *mv = p_index(d, p_string("message"));
        PValue *md = deref(mv);
        std::string s;
        if (md && tagof(md) == V_STRING) s.assign(md->as.string.data, (size_t)md->as.string.len);
        p_pop(mark);
        if (!s.empty()) return s;
    }
    if (d && tagof(d) == V_STRING) return std::string(d->as.string.data, (size_t)d->as.string.len);
    return "exception in callback";
}

PValue *bi_cbFail(PEnv *env, int64_t n, PValue **a) {
    std::string msg = n > 0 ? errorMessageOf(a[0]) : "exception in callback";
    p_env_define(env, "cbError", p_string_len(msg.data(), (int64_t)msg.size()));
    return p_nil();
}

struct CallbackCtx {
    PValue *fn = nullptr; // retained here
    std::shared_ptr<ParsedSig> sig;
    std::vector<ffi_type_p> argTypes; // owned by ctx: ffi_cif keeps a pointer to this array
    ffi_cif_storage cif;
    void *closure = nullptr;
    void *code = nullptr;
};

void cbHandler(void *cif_, void *ret, void **args, void *userdata) {
    (void)cif_;
    CallbackCtx *ctx = (CallbackCtx *)userdata;
    int64_t mark = p_mark();
    PEnv *cap = p_env_new(nullptr);
    p_env_define(cap, "target", ctx->fn);
    p_env_define(cap, "nargs", p_int((long long)ctx->sig->args.size()));
    char nm[24];
    for (size_t i = 0; i < ctx->sig->args.size(); i++) {
        std::snprintf(nm, sizeof nm, "a%zu", i);
        p_env_define(cap, nm, fromStorage(args[i], ctx->sig->args[i]));
    }
    PValue *tryFn = p_function(bi_cbInvoke, cap, "", 0, 0, 0);
    PValue *catchFn = p_function(bi_cbFail, cap, "", 1, 0, 0);
    int64_t status = P_TRY_NORMAL;
    PValue *outVal = nullptr, *outErr = nullptr;
    p_try_exec(tryFn, catchFn, nullptr, &status, &outVal, &outErr);

    bool failed = false;
    std::string msg;
    {
        PValue *ev = p_env_get(cap, "cbError");
        PValue *ed = deref(ev);
        if (ed && tagof(ed) == V_STRING) {
            failed = true;
            msg.assign(ed->as.string.data, (size_t)ed->as.string.len);
        }
    }
    if (!failed && status == P_TRY_EXCEPTION) {
        failed = true;
        msg = errorMessageOf(outErr);
    }
    int rk = ctx->sig->ret;
    if (failed) {
        if (g_pendingCallbackError.empty()) g_pendingCallbackError = msg;
        std::memset(ret, 0, sizeFor(rk) ? sizeFor(rk) : sizeof(void *));
    } else {
        std::vector<char *> arena;
        if (!toStorage(outVal, rk, (unsigned char *)ret, arena)) {
            if (g_pendingCallbackError.empty())
                g_pendingCallbackError = "callback returned a value of the wrong type";
            std::memset(ret, 0, sizeFor(rk) ? sizeFor(rk) : sizeof(void *));
            freeArena(arena);
        }
        // String/pointer results keep their copies alive on purpose:
        // the C caller may read them after this callback returns.
    }
    p_pop(mark);
}

std::mutex g_cbMutex;
std::unordered_map<long long, CallbackCtx *> g_callbacks;

// ---------------- libraries ----------------

std::mutex g_libMutex;
std::unordered_map<long long, void *> g_libs;
long long g_nextLib = 1;

void *libPtr(long long h, const char *fn) {
    if (h == 0) return nullptr; // main program handle
    std::lock_guard<std::mutex> lock(g_libMutex);
    auto it = g_libs.find(h);
    if (it == g_libs.end()) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "raw.ffi.%s: invalid library handle %lld", fn, h);
        rawi::fail(P_ERR_TYPE, msg);
    }
    return it->second;
}

PValue *bi_load(PEnv *, int64_t n, PValue **a) {
    if (n == 0) return p_int(0); // main program
    const char *d; size_t len;
    if (!rawi::strArg(a, n, 0, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.ffi.load: expects a library path (or no argument for the main program)");
    std::string path(d, len);
    void *h = path.empty() ? nullptr : osDlopen(path.c_str());
#if RAW_WINDOWS
    if (!h && path.empty()) h = (void *)GetModuleHandleA(nullptr);
#else
    if (!h && path.empty()) h = dlopen(nullptr, RTLD_NOW | RTLD_LOCAL);
#endif
    if (!h) {
        std::string e = osDlerror();
        rawi::fail(P_ERR_IO, (std::string("raw.ffi.load: cannot load '") + path + "': " + e).c_str());
    }
    std::lock_guard<std::mutex> lock(g_libMutex);
    long long handle = g_nextLib++;
    g_libs[handle] = h;
    return p_int(handle);
}

long long symLookup(long long lib, const std::string &name, const char *fn) {
    void *base = libPtr(lib, fn);
    void *p = osDlsym(base, name.c_str());
    if (!p) {
        std::string e = osDlerror();
        rawi::fail(P_ERR_IO, (std::string("raw.ffi.sym: symbol '") + name + "' not found: " + e).c_str());
    }
    return (long long)(intptr_t)p;
}

PValue *bi_sym(PEnv *, int64_t n, PValue **a) {
    long long lib;
    const char *d; size_t len;
    if (!rawi::intArg(a, n, 0, lib) || !rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.ffi.sym: expects (library, name)");
    std::string name(d, len);
    return p_int(symLookup(lib, name, "sym"));
}

PValue *bi_bound(PEnv *env, int64_t n, PValue **a) {
    long long addr = 0;
    std::string sig, name = "call";
    {
        PValue *d = deref(p_env_get(env, "addr"));
        if (d && p_is_int(d)) addr = p_as_int(d);
    }
    {
        PValue *d = deref(p_env_get(env, "sig"));
        if (d && tagof(d) == V_STRING) sig.assign(d->as.string.data, (size_t)d->as.string.len);
    }
    {
        PValue *d = deref(p_env_get(env, "name"));
        if (d && tagof(d) == V_STRING) name.assign(d->as.string.data, (size_t)d->as.string.len);
    }
    return invokeCall(addr, sig, name.c_str(), a, n);
}

PValue *makeBound(long long addr, const std::string &sig, const std::string &name, PEnv *env) {
    PEnv *cap = p_env_new(env);
    p_env_define(cap, "addr", p_int(addr));
    p_env_define(cap, "sig", p_string_len(sig.data(), (int64_t)sig.size()));
    p_env_define(cap, "name", p_string_len(name.data(), (int64_t)name.size()));
    return p_function(bi_bound, cap, "", -1, 0, 0);
}

PValue *bi_func(PEnv *env, int64_t n, PValue **a) {
    long long lib;
    const char *d1, *d2;
    size_t l1, l2;
    if (!rawi::intArg(a, n, 0, lib) || !rawi::strArg(a, n, 1, &d1, &l1) || !rawi::strArg(a, n, 2, &d2, &l2))
        rawi::fail(P_ERR_TYPE, "raw.ffi.func: expects (library, name, signature)");
    std::string name(d1, l1), sig(d2, l2);
    requireFfi("func");
    std::string perr;
    if (!getSig(sig, perr))
        rawi::fail(P_ERR_TYPE, (std::string("raw.ffi.func: bad signature: ") + perr).c_str());
    long long addr = symLookup(lib, name, "func");
    return makeBound(addr, sig, name, env);
}

PValue *bi_call(PEnv *, int64_t n, PValue **a) {
    long long addr;
    const char *d; size_t len;
    if (n < 2 || !rawi::intArg(a, n, 0, addr) || !rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.ffi.call: expects (address, signature, args...)");
    std::string sig(d, len);
    return invokeCall(addr, sig, "call", a + 2, n - 2);
}

PValue *bi_close(PEnv *, int64_t n, PValue **a) {
    long long lib;
    if (!rawi::intArg(a, n, 0, lib))
        rawi::fail(P_ERR_TYPE, "raw.ffi.close: expects a library handle");
    if (lib == 0)
        rawi::fail(P_ERR_TYPE, "raw.ffi.close: cannot close the main program");
    void *h = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_libMutex);
        auto it = g_libs.find(lib);
        if (it == g_libs.end()) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.ffi.close: invalid library handle %lld", lib);
            rawi::fail(P_ERR_TYPE, msg);
        }
        h = it->second;
        g_libs.erase(it);
    }
    osDlclose(h);
    return p_nil();
}

// ---------------- public API ----------------

PValue *bi_callback(PEnv *, int64_t n, PValue **a) {
    requireFfi("callback");
    const char *d; size_t len;
    if (!rawi::strArg(a, n, 0, &d, &len) || n < 2)
        rawi::fail(P_ERR_TYPE, "raw.ffi.callback: expects (signature, function)");
    PValue *fn = deref(a[1]);
    if (!fn || tagof(fn) != V_FUNCTION)
        rawi::fail(P_ERR_TYPE, "raw.ffi.callback: expects (signature, function)");
    std::string sigText(d, len);
    std::string perr;
    auto sig = getSig(sigText, perr);
    if (!sig)
        rawi::fail(P_ERR_TYPE, (std::string("raw.ffi.callback: bad signature: ") + perr).c_str());
    if (sig->variadic)
        rawi::fail(P_ERR_TYPE, "raw.ffi.callback: variadic signatures are not supported");

    CallbackCtx *ctx = new CallbackCtx();
    ctx->fn = p_retain(fn);
    ctx->sig = sig;
    for (int k : sig->args) ctx->argTypes.push_back(typeFor(k));
    std::memset(&ctx->cif, 0, sizeof(ctx->cif));
    int st = g_ffi.prep_cif(&ctx->cif, g_ffi.abi, (unsigned)sig->args.size(),
                            typeFor(sig->ret), ctx->argTypes.empty() ? nullptr : ctx->argTypes.data());
    if (st != 0) {
        p_release(ctx->fn);
        delete ctx;
        rawi::fail(P_ERR_TYPE, "raw.ffi.callback: ffi_prep failed");
    }
    void *code = nullptr;
    void *closure = g_ffi.closure_alloc(512, &code);
    if (!closure || !code) {
        p_release(ctx->fn);
        delete ctx;
        rawi::fail(P_ERR_MEMORY, "raw.ffi.callback: ffi_closure_alloc failed");
    }
    st = g_ffi.prep_closure_loc(closure, &ctx->cif, (void *)&cbHandler, ctx, code);
    if (st != 0) {
        g_ffi.closure_free(closure);
        p_release(ctx->fn);
        delete ctx;
        rawi::fail(P_ERR_TYPE, "raw.ffi.callback: ffi_prep_closure_loc failed");
    }
    ctx->closure = closure;
    ctx->code = code;
    long long addr = (long long)(intptr_t)code;
    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_callbacks[addr] = ctx;
    }
    return p_int(addr);
}

PValue *bi_releaseCallback(PEnv *, int64_t n, PValue **a) {
    long long addr;
    if (!rawi::intArg(a, n, 0, addr))
        rawi::fail(P_ERR_TYPE, "raw.ffi.releaseCallback: expects a callback address");
    CallbackCtx *ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        auto it = g_callbacks.find(addr);
        if (it != g_callbacks.end()) {
            ctx = it->second;
            g_callbacks.erase(it);
        }
    }
    if (!ctx) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "raw.ffi.releaseCallback: unknown callback %lld", addr);
        rawi::fail(P_ERR_TYPE, msg);
    }
    g_ffi.closure_free(ctx->closure);
    p_release(ctx->fn);
    delete ctx;
    return p_nil();
}

PValue *bi_errno(PEnv *, int64_t, PValue **) { return p_int((long long)g_lastErrno); }

PValue *bi_strerror(PEnv *, int64_t n, PValue **a) {
    long long code;
    if (!rawi::intArg(a, n, 0, code))
        rawi::fail(P_ERR_TYPE, "raw.ffi.strerror: expects an error code");
#if RAW_WINDOWS
    char *msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
                   nullptr, (DWORD)code, 0, (char *)&msg, 0, nullptr);
    std::string s = msg ? msg : std::strerror((int)code);
    if (msg) LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return rawi::makeStr(s);
#else
    return p_string(std::strerror((int)code));
#endif
}

} // namespace

void raw_ffi_define(PEnv *env) {
    PValue *ffi = p_map();
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(ffi, name, p_function(fn, env, "", params, 0, 0));
    };
    def("load", bi_load, 1);
    def("sym", bi_sym, 2);
    def("func", bi_func, 3);
    def("call", bi_call, -1);
    def("callback", bi_callback, 2);
    def("releaseCallback", bi_releaseCallback, 1);
    def("close", bi_close, 1);
    def("errno", bi_errno, 0);
    def("strerror", bi_strerror, 1);
    p_env_define(env, "ffi", ffi);
}
