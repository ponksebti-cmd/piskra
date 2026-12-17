// Piskra compiler driver.
// Usage:
//   piskra compile <file.pis> [-o <bin>] [--ssa <file>] [--keep-ssa] [--platform <name>]
//   piskra run <file.pis>        (compile + run)
//   piskra check <file.pis>      (syntax check)
// --platform <windows|linux|macos> selects the target platform for
// compile-time platform-specific declarations (default: host OS).
//   piskra help
#include "dynamic_codegen.h"
#include "lexer.h"
#include "parser.h"
#include "semantic.h"
#include "util.h"

#if !defined(_WIN32)
#include <unistd.h>
#include <sys/wait.h>
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#if defined(_WIN32)
#include <direct.h> // _fullpath/_MAX_PATH for module path canonicalization
#else
#include <limits.h> // realpath for module path canonicalization
#endif
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <set>
#include <map>
#include <cctype>
#ifndef PISKRA_VERSION
#define PISKRA_VERSION "0.1.0"
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace {

std::string g_targetPlatform; // --platform override; empty means host OS
bool g_runOnHost = false; // run executes host code; --platform still selects declarations

struct Args {
    std::string mode;     // compile | run | check | help
    std::string file;
    std::string out;      // output binary
    std::string ssaFile;  // optional ssa output
    bool keepSsa = false;
    std::vector<std::string> programArgs; // after `--` in run mode
};

static std::string artifactName(const std::string& name) {
    static const std::string id = [] {
#if defined(_WIN32)
        return std::to_string(GetCurrentProcessId());
#else
        return std::to_string(getpid());
#endif
    }();
    return "piskra_" + id + "_" + name;
}

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        std::cerr << "error: cannot open '" << path << "'\n";
        std::exit(1);
    }
    std::ostringstream ss; ss << in.rdbuf();
    return ss.str();
}

std::string executableDir() {
    // Locate the piskra binary itself so repo-relative lookups work from
    // any working directory.
    char buf[4096] = {0};
#ifdef __APPLE__
    uint32_t pathSize = 0;
    _NSGetExecutablePath(nullptr, &pathSize);
    std::vector<char> macPath(pathSize + 1, '\0');
    if (_NSGetExecutablePath(macPath.data(), &pathSize) == 0) {
        std::string path(macPath.data());
        size_t slash = path.rfind('/');
        if (slash != std::string::npos) return path.substr(0, slash);
    }
#elif defined(_WIN32)
    DWORD len = GetModuleFileNameA(nullptr, buf, (DWORD)sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        std::string path(buf);
        size_t slash = path.find_last_of("/\\");
        if (slash != std::string::npos) return path.substr(0, slash);
    }
#else
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        std::string p(buf);
        size_t slash = p.rfind('/');
        if (slash != std::string::npos) return p.substr(0, slash);
    }
#endif
    return ".";
}

std::string findQbe() {
    // explicit env var
    const char* env = std::getenv("QBE_BIN");
    if (env && *env) return env;
#if defined(_WIN32)
    const char* exeName = "qbe.exe";
#else
    const char* exeName = "qbe";
#endif
    // built in repo (relative to the piskra binary)
    std::string repoQbe = executableDir() + "/.qbe-build/qbe/" + exeName;
    std::ifstream check(repoQbe);
    if (check.good()) return repoQbe;
    // installed layout
    std::string installedQbe = executableDir() + "/../libexec/piskra/" + exeName;
    std::ifstream installedCheck(installedQbe);
    if (installedCheck.good()) return installedQbe;
    // built in repo (relative to cwd)
    std::string cwdQbe = std::string(".qbe-build/qbe/") + exeName;
    std::ifstream check2(cwdQbe);
    if (check2.good()) return cwdQbe;
    // system path
    return exeName;
}

std::string runtimeSource() {
    if (const char* dir = std::getenv("PISKRA_RUNTIME_DIR")) { std::string p = std::string(dir) + "/piskra_dynamic.c"; std::ifstream f(p); if (f.good()) return p; }
    for (const std::string& p : {executableDir() + "/runtime/piskra_dynamic.c", executableDir() + "/../lib/piskra/runtime/piskra_dynamic.c", std::string("runtime/piskra_dynamic.c")}) { std::ifstream f(p); if (f.good()) return p; }
    return "runtime/piskra_dynamic.c";
}

std::string shellQuote(const std::string& value);
std::string compilerCommand(const char *variable, const char *fallback) {
    const char *configured = std::getenv(variable);
    const std::string text = configured && *configured ? configured : fallback;
    std::string out, token; char quote = 0; bool escaped = false, started = false;
    auto flush = [&]() { if (started) { if (!out.empty()) out += " "; out += shellQuote(token); token.clear(); started = false; } };
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (escaped) { token += c; started = true; escaped = false; continue; }
        if (c == '\\' && quote != '\'' && i + 1 < text.size() && (text[i+1] == ' ' || text[i+1] == '\t' || text[i+1] == '"' || text[i+1] == '\'' || text[i+1] == '\\')) { escaped = true; started = true; continue; }
        if (quote) { if (c == quote) quote = 0; else token += c; started = true; continue; }
        if (c == '\'' || c == '"') { quote = c; started = true; continue; }
        if (c == ' ' || c == '\t' || c == '\n') { flush(); continue; }
        token += c; started = true;
    }
    if (escaped) token += '\\';
    flush(); return out;
}
std::string cCompiler() { return compilerCommand("CC", "cc"); }
std::string cxxCompiler() { return compilerCommand("CXX", "c++"); }
std::string targetPlatform() { return g_runOnHost || g_targetPlatform.empty() ? piskra::hostPlatformName() : g_targetPlatform; }
bool targetWindows() { return targetPlatform() == "windows"; }
bool hostWindows() { return piskra::hostPlatformName() == "windows"; }
bool hostX64() {
#if defined(__x86_64__) || defined(_M_X64)
    return true;
#else
    return false;
#endif
}
bool validateNativeTarget(bool running) {
    const std::string host = piskra::hostPlatformName(), target = targetPlatform();
    if (target == host) {
        if (target == "windows" && !hostX64()) { std::cerr << "error: Windows ARM64 native code generation is not supported (x86-64 is supported)\n"; return false; }
        return true;
    }
    if (running) { std::cerr << "error: cannot run a " << target << " binary on " << host << "; use compile and run it on the target platform\n"; return false; }
    if (target == "windows" && hostX64()) {
        const char *cc = std::getenv("CC");
        if (!cc || !*cc) { std::cerr << "error: Windows cross-compilation requires CC (and CXX for modules), e.g. MinGW-w64 or Zig cc/c++ with -target x86_64-windows-gnu\n"; return false; }
        return true;
    }
    std::cerr << "error: native cross-compilation from " << host << " to " << target << " is not supported; --platform can still select declarations for check\n";
    return false;
}

std::string qbeTargetArgs() {
    const std::string target = targetPlatform();
    if (target == "windows") return " -t amd64_windows -G w";
    if (target == "macos") {
#if defined(__arm64__) || defined(__aarch64__)
        return " -t arm64 -G m";
#else
        return " -t amd64_sysv -G m";
#endif
    }
#if defined(__aarch64__) || defined(__arm64__)
    return " -t arm64 -G e";
#elif defined(__riscv) && __riscv_xlen == 64
    return " -t rv64 -G e";
#else
    return " -t amd64_sysv -G e";
#endif
}

std::string qbeLinkArgs() {
    if (targetPlatform() == "macos") {
#if defined(__arm64__) || defined(__aarch64__)
        return " -arch arm64";
#else
        return " -arch x86_64";
#endif
    }
    return "";
}

std::string shellQuote(const std::string& value) {
#if defined(_WIN32)
    // cmd.exe / MinGW CRT argv rules: double-quote the value and
    // backslash-escape embedded double quotes.
    std::string out = "\"";
    for (char c : value) {
        if (c == '"') out += "\\\"";
        else out += c;
    }
    out += "\"";
    return out;
#else
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
#endif
}

std::string trim(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

bool splitInstruction(const std::string& line, std::string& opcode, std::vector<std::string>& operands) {
    std::string text = trim(line);
    const size_t space = text.find_first_of(" \t");
    if (space == std::string::npos) return false;
    opcode = text.substr(0, space);
    text = trim(text.substr(space + 1));
    operands.clear();
    size_t start = 0;
    while (start <= text.size()) {
        size_t comma = text.find(',', start);
        operands.push_back(trim(text.substr(start, comma == std::string::npos ? comma : comma - start)));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return true;
}

struct MachSymbol {
    std::string name;
    long long addend = 0;
    std::string addendText;
};

bool parseMachSymbol(const std::string& text, MachSymbol& result) {
    size_t split = std::string::npos;
    for (size_t i = 1; i < text.size(); ++i) {
        if (text[i] == '+' || text[i] == '-') { split = i; break; }
    }
    result.name = split == std::string::npos ? text : text.substr(0, split);
    result.addendText = split == std::string::npos ? "" : text.substr(split);
    result.addend = 0;
    if (split != std::string::npos) {
        try { result.addend = std::stoll(result.addendText); }
        catch (...) { return false; }
    }
    return !result.name.empty();
}

std::string resolvedMachSymbol(const std::string& name, const std::set<std::string>& definitions, bool& isLocal) {
    if (definitions.count(name)) { isLocal = true; return name; }
    if (name.size() > 2 && name[0] == '.' && name[1] == 'L') {
        std::string machoLocal = name.substr(1);
        if (definitions.count(machoLocal)) { isLocal = true; return machoLocal; }
    }
    if (!name.empty() && name[0] != '_') {
        std::string underscored = "_" + name;
        if (definitions.count(underscored)) { isLocal = true; return underscored; }
    }
    isLocal = false;
    return !name.empty() && name[0] == '_' ? name : "_" + name;
}

[[maybe_unused]] bool fixArm64MachOAssembly(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) { error = "cannot read QBE assembly"; return false; }
    std::vector<std::string> lines;
    std::string line;
    std::set<std::string> definitions;
    while (std::getline(in, line)) {
        std::string text = trim(line);
        const size_t colon = text.find(':');
        if (colon != std::string::npos && text.find_first_of(" \t") == std::string::npos)
            definitions.insert(text.substr(0, colon));
        lines.push_back(line);
    }

    std::vector<std::string> fixed;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string op1, op2;
        std::vector<std::string> a1, a2;
        if (!splitInstruction(lines[i], op1, a1) || op1 != "adrp" || a1.size() != 2 || i + 1 >= lines.size() ||
            !splitInstruction(lines[i + 1], op2, a2) || op2 != "add" || a2.size() != 3 ||
            a1[0] != a2[0] || a2[0] != a2[1] || a2[2].rfind("#:lo12:", 0) != 0) {
            fixed.push_back(lines[i]);
            continue;
        }
        MachSymbol page, low;
        if (!parseMachSymbol(a1[1], page) || !parseMachSymbol(a2[2].substr(7), low) ||
            page.name != low.name || page.addend != low.addend) {
            fixed.push_back(lines[i]);
            continue;
        }

        bool isLocal = false;
        std::string symbol = resolvedMachSymbol(page.name, definitions, isLocal);
        if (isLocal) {
            fixed.push_back("\tadrp\t" + a1[0] + ", " + symbol + page.addendText + "@PAGE");
            fixed.push_back("\tadd\t" + a1[0] + ", " + a1[0] + ", " + symbol + page.addendText + "@PAGEOFF");
        } else {
            fixed.push_back("\tadrp\t" + a1[0] + ", " + symbol + "@GOTPAGE");
            fixed.push_back("\tldr\t" + a1[0] + ", [" + a1[0] + ", " + symbol + "@GOTPAGEOFF]");
            if (page.addend) {
                const unsigned long long magnitude = page.addend < 0
                    ? static_cast<unsigned long long>(-(page.addend + 1)) + 1
                    : static_cast<unsigned long long>(page.addend);
                if (magnitude > 1048320) { error = "external Mach-O relocation addend is too large"; return false; }
                unsigned long long remaining = magnitude;
                while (remaining) {
                    const unsigned long long chunk = remaining > 4095 ? 4095 : remaining;
                    fixed.push_back(std::string("\t") + (page.addend < 0 ? "sub" : "add") + "\t" + a1[0] + ", " + a1[0] + ", #" + std::to_string(chunk));
                    remaining -= chunk;
                }
            }
        }
        ++i;
    }

    std::ofstream out(path);
    if (!out) { error = "cannot rewrite QBE assembly for Mach-O arm64"; return false; }
    for (const auto& fixedLine : fixed) out << fixedLine << '\n';
    return true;
}

bool finalizeQbeAssembly(const std::string& path, std::string& error) {
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
    return fixArm64MachOAssembly(path, error);
#else
    (void)path; (void)error;
    return true;
#endif
}

int runCommand(const std::string& cmd, std::ostream& log) {
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return -1;
    std::vector<char> buf(4096);
    size_t n;
    int status = 0;
    std::string body;
    while ((n = fread(buf.data(), 1, buf.size(), pipe)) > 0)
        body.append(buf.data(), n);
    status = pclose(pipe);
    log << body;
    if (status == -1) return -2;
#if defined(_WIN32)
    return status == 0 ? 0 : 1;
#else
    if (WEXITSTATUS(status) != 0) return WEXITSTATUS(status);
    return 0;
#endif
}

int compileLegacyProgram(piskra::Program& program, const std::string& outBin, const std::string& ssaFile, bool keepSsa) {
    // Semantic analysis (const enforcement, annotation checking, ...) runs
    // before code generation; failures are compile-time errors.
    try {
        piskra::checkProgram(program);
    } catch (const piskra::CompileError& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    // Every source program lowers through the same dynamic-value backend.
    piskra::DynamicCodegen dynamicCodegen(program);
    std::string il = dynamicCodegen.emitProgram();
    std::string ilFile = ssaFile.empty() ? artifactName("program.ssa") : ssaFile;
    std::string asmFile = ilFile + ".s";
    {
        std::ofstream out(ilFile);
        if (!out) { std::cerr << "error: cannot write QBE IL file\n"; return 1; }
        out << il;
    }
    std::ostringstream qbeLog;
    std::string qbeCommand = shellQuote(findQbe()) + qbeTargetArgs() + " -o " + shellQuote(asmFile) + " " + shellQuote(ilFile);
    int qbeStatus = runCommand(qbeCommand, qbeLog);
    if (qbeStatus != 0) {
        if (!keepSsa) std::remove(ilFile.c_str());
        std::cerr << "error: QBE failed for dynamic program\n" << qbeLog.str() << "\n";
        return 1;
    }
    std::string asmError;
    if (!finalizeQbeAssembly(asmFile, asmError)) {
        std::cerr << "error: " << asmError << "\n";
        return 1;
    }
    std::string runtimeC = runtimeSource();
    std::ostringstream linkLog;
    std::string linkCommand = cCompiler() + qbeLinkArgs() + " -O2 -pthread " + shellQuote(asmFile) + " " + shellQuote(runtimeC) + " -o " + shellQuote(outBin) + " -lm";
    if (targetWindows()) linkCommand += " -lws2_32";
    int linkStatus = runCommand(linkCommand, linkLog);
    if (linkStatus != 0) {
        if (!keepSsa) { std::remove(ilFile.c_str()); std::remove(asmFile.c_str()); }
        std::cerr << "error: dynamic native link failed\n" << linkLog.str() << "\n";
        return 1;
    }
    if (!keepSsa) { std::remove(ilFile.c_str()); std::remove(asmFile.c_str()); }
    return 0;
}

// ---------- modules ----------
// A multi-file program is a graph of modules discovered from the entry
// file's import statements. Piskra modules compile to one QBE IL file each
// (symbol-prefixed); native modules (.cpp/.cc/.c) compile to objects whose
// registration entry point is piskra_register_<name> with the ordinary
// PFunction signature, called with the module's exports environment.
// .o/.a/.lib imports are linked as-is under the same convention.
struct ModuleInfo {
    std::string path;      // resolved, normalized absolute path
    std::string key;       // registry key "m<index>"
    std::string display;   // basename without extension (messages, printing)
    bool native = false;
    bool shared = false;   // .so/.dll/.dylib: dlopen'ed at runtime, not linked
    bool builtin = false;  // provided by the runtime itself (e.g. "math")
    std::string nativeSymbol; // piskra_register_<sanitized display>
    piskra::Program program;  // Piskra modules only
    std::set<std::string> exports;
    std::vector<std::string> exportOrder;
    std::map<std::string, std::string> importKeys;    // as written -> registry key
    std::map<std::string, size_t> importTargets;      // as written -> module index
};

bool fileExists(const std::string& path) {
    std::ifstream in(path);
    return in.good();
}

std::string pathDirOf(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    if (s == std::string::npos) return ".";
    if (s == 0) return "/";
    return p.substr(0, s);
}

std::string pathBaseOf(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}

std::string pathExtOf(const std::string& p) {
    std::string b = pathBaseOf(p);
    size_t d = b.rfind('.');
    return d == std::string::npos ? std::string() : b.substr(d);
}

std::string normalizePath(const std::string& p) {
    std::string abs = p;
    bool isAbs = !p.empty() && (p[0] == '/' || p[0] == '\\' || (p.size() > 1 && p[1] == ':'));
    if (!isAbs) {
        char cwd[4096] = {0};
#if defined(_WIN32)
        GetCurrentDirectoryA(sizeof(cwd), cwd);
#else
        if (!getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
#endif
        abs = std::string(cwd) + "/" + p;
    }
    std::vector<std::string> parts;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty() || cur == ".") { cur.clear(); return; }
        if (cur == "..") {
            if (!parts.empty()) parts.pop_back();
        } else parts.push_back(cur);
        cur.clear();
    };
    for (size_t i = 0; i <= abs.size(); ++i) {
        char c = i < abs.size() ? abs[i] : '/';
        if (c == '/' || c == '\\') flush();
        else cur += c;
    }
    std::string out;
    if (!abs.empty() && (abs[0] == '/' || abs[0] == '\\')) out = "/";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (!out.empty() && out.back() != '/') out += '/';
        out += parts[i];
    }
    // Canonicalize through the filesystem when the path exists, so the same
    // file reached via different spellings (symlinks, ./, ../) maps to one
    // module identity and loads exactly once. Nonexistent paths keep the
    // lexical form; the missing-module error names it.
#if defined(_WIN32)
    {
        char full[_MAX_PATH];
        if (_fullpath(full, out.c_str(), _MAX_PATH)) return full;
    }
#else
    {
        char *rp = realpath(out.c_str(), nullptr);
        if (rp) { std::string r = rp; free(rp); return r; }
    }
#endif
    return out;
}

std::string sanitizeSymbol(const std::string& name) {
    std::string out;
    for (char c : name) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') out += c;
        else out += '_';
    }
    if (out.empty() || (out[0] >= '0' && out[0] <= '9')) out = "_" + out;
    return out;
}

bool isSharedExt(const std::string& ext);

bool isNativeExt(const std::string& ext) {
    return ext == ".cpp" || ext == ".cc" || ext == ".c" || ext == ".o" || ext == ".a" || ext == ".lib" || isSharedExt(ext);
}

bool isSharedExt(const std::string& ext) {
    return ext == ".so" || ext == ".dll" || ext == ".dylib";
}

void collectModuleExports(ModuleInfo& mi) {
    auto addExport = [&](const std::string& name, const piskra::Pos& pos) {
        if (mi.exports.count(name))
            throw piskra::CompileError(pos.str() + ": duplicate export '" + name + "' in module '" + mi.display + "'", pos);
        mi.exports.insert(name);
        mi.exportOrder.push_back(name);
    };
    for (const auto& fn : mi.program.funcs)
        if (fn.isExport && !fn.extension) addExport(fn.name, fn.pos);
    for (const auto& fn : mi.program.funcs) {
        if (fn.name != "main") continue;
        for (const auto& stmt : fn.body) {
            if (!stmt->isExport) continue;
            if (stmt->kind == piskra::StmtKind::Assign && stmt->target && stmt->target->kind == piskra::ExprKind::Ident)
                addExport(stmt->target->name, stmt->pos);
            else if (stmt->kind == piskra::StmtKind::Destructure)
                for (const auto& n : stmt->names) if (n != "_") addExport(n, stmt->pos);
        }
        break;
    }
}

struct BuiltinModuleInfo {
    const char* name;
    const char* exportsCsv;
};

static const BuiltinModuleInfo kBuiltinModules[] = {
    {"math", "PI,E,TAU,sqrt,pow,abs,floor,ceil,round,sin,cos,tan,asin,acos,atan,atan2,exp,log,log10,min,max,random,randomseed"},
    {"time", "now,monotonic,sleep,utc,local,format,dateString,parse"},
    {"raw", "memory,os,fs,ffi,net,sync"},
    {"fs", "readFile,writeFile,appendFile,readLines,writeLines,readJson,writeJson,open,exists,isDir,isFile,stat,size,list,cwd,chdir,home,mkdir,removeFile,removeDir,removeAll,move,rename,copy,tempDir,tempFile,join,basename,dirname,ext,norm,abs,SEEK_SET,SEEK_CUR,SEEK_END"},
    {"json", "parse,stringify,validate,minify,pretty,typeOf,isObject,isArray"},
    {"requests", "request,get,post,put,patch,delete,head,options,session,raw,connect,poolStats,poolDrain"},
    {"crypto", "hexEncode,hexDecode,base64Encode,base64Decode,base64UrlEncode,base64UrlDecode,hash,md5,sha1,sha224,sha256,sha384,sha512,sha3_256,sha3_512,blake2b,blake2s,hmac,pbkdf2,newHash,aesGcmEncrypt,aesGcmDecrypt,aesCbcEncrypt,aesCbcDecrypt,aesCtrEncrypt,aesCtrDecrypt,randomBytes,randomInt,uuid4,constantTimeCompare"},
    {"regex", "compile,escape,match,search,find,findall,finditer,split,replace"},
};

const BuiltinModuleInfo* findBuiltinModule(const std::string& name) {
    for (const auto& bm : kBuiltinModules)
        if (name == bm.name) return &bm;
    return nullptr;
}

std::vector<ModuleInfo> buildModuleGraph(const std::string& entryFile) {
    std::vector<ModuleInfo> mods;
    std::map<std::string, size_t> byPath;
    auto addModule = [&](const std::string& canon) -> size_t {
        auto it = byPath.find(canon);
        if (it != byPath.end()) return it->second;
        size_t idx = mods.size();
        byPath[canon] = idx;
        ModuleInfo mi;
        mi.path = canon;
        mi.key = "m" + std::to_string(idx);
        std::string base = pathBaseOf(canon);
        std::string ext = pathExtOf(canon);
        mi.display = ext.empty() ? base : base.substr(0, base.size() - ext.size());
        mi.native = isNativeExt(ext);
        mi.shared = isSharedExt(ext);
        mi.nativeSymbol = "piskra_register_" + sanitizeSymbol(mi.display);
        mods.push_back(std::move(mi));
        return idx;
    };
    auto addBuiltinModule = [&](const BuiltinModuleInfo& bm) -> size_t {
        std::string canon = std::string("::builtin::") + bm.name;
        auto it = byPath.find(canon);
        if (it != byPath.end()) return it->second;
        size_t idx = mods.size();
        byPath[canon] = idx;
        ModuleInfo mi;
        mi.path = canon;
        mi.key = bm.name;
        mi.display = bm.name;
        mi.builtin = true;
        std::string csv = bm.exportsCsv;
        size_t start = 0;
        while (start < csv.size()) {
            size_t comma = csv.find(',', start);
            std::string name = csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!name.empty()) { mi.exports.insert(name); mi.exportOrder.push_back(name); }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        mods.push_back(std::move(mi));
        return idx;
    };
    std::vector<size_t> worklist;
    std::set<size_t> parsed;
    worklist.push_back(addModule(normalizePath(entryFile)));
    while (!worklist.empty()) {
        size_t idx = worklist.back();
        worklist.pop_back();
        if (parsed.count(idx)) continue;
        parsed.insert(idx);
        if (mods[idx].native || mods[idx].builtin) continue;
        {
            ModuleInfo& mi = mods[idx];
            std::string source = slurp(mi.path);
            auto tokens = piskra::lex(source, mi.path);
            piskra::Parser parser(tokens, mi.path);
            if (!g_targetPlatform.empty()) parser.setTargetPlatform(g_targetPlatform);
            mi.program = parser.parseProgram();
            collectModuleExports(mi);
        }
        struct PendingImport { std::string written; piskra::Pos pos; };
        std::vector<PendingImport> pending;
        for (const auto& fn : mods[idx].program.funcs) {
            if (fn.name != "main") continue;
            for (const auto& stmt : fn.body)
                if (stmt->kind == piskra::StmtKind::Import) pending.push_back({stmt->modPath, stmt->pos});
            break;
        }
        std::string myDir = pathDirOf(mods[idx].path);
        for (const auto& imp : pending) {
            bool absoluteWritten = !imp.written.empty() && (imp.written[0] == '/' || imp.written[0] == '\\');
            auto tryCandidate = [&](const std::string& rel, std::string& resolved) {
                std::string full = absoluteWritten ? rel : myDir + "/" + rel;
                if (!fileExists(full)) return false;
                resolved = normalizePath(full);
                return true;
            };
            std::string resolved;
            bool found = false;
            std::string ext = pathExtOf(imp.written);
            if (ext == ".pis" || isNativeExt(ext)) {
                found = tryCandidate(imp.written, resolved);
            } else {
                found = tryCandidate(imp.written + ".pis", resolved) ||
                        tryCandidate(imp.written + ".so", resolved) ||
                        tryCandidate(imp.written + ".dll", resolved) ||
                        tryCandidate(imp.written + ".dylib", resolved) ||
                        tryCandidate(imp.written + ".cpp", resolved) ||
                        tryCandidate(imp.written + ".cc", resolved) ||
                        tryCandidate(imp.written + ".c", resolved) ||
                        tryCandidate(imp.written, resolved);
            }
            if (!found) {
                // No file by that name: a bare name may be a built-in module
                // shipped with the runtime (e.g. "math").
                if (const BuiltinModuleInfo* bm = findBuiltinModule(imp.written)) {
                    size_t tidx = addBuiltinModule(*bm);
                    mods[idx].importKeys[imp.written] = mods[tidx].key;
                    mods[idx].importTargets[imp.written] = tidx;
                    continue;
                }
                throw piskra::CompileError(imp.pos.str() + ": cannot find module '" + imp.written + "'", imp.pos);
            }
            size_t tidx = addModule(resolved);
            mods[idx].importKeys[imp.written] = mods[tidx].key;
            mods[idx].importTargets[imp.written] = tidx;
            if (!parsed.count(tidx)) worklist.push_back(tidx);
        }
    }
    // Resolve re-export aliases (`export {x} from "..."`) against the fully
    // built graph. Fixpoint iteration handles chains and cycles; exports
    // from native sources are validated at runtime instead.
    {
        std::vector<std::set<std::string>> directExports(mods.size());
        for (size_t i = 0; i < mods.size(); ++i) directExports[i] = mods[i].exports;
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < mods.size(); ++i) {
                if (mods[i].native || mods[i].builtin) continue;
                for (const auto& fn : mods[i].program.funcs) {
                    if (fn.name != "main") continue;
                    for (const auto& stmt : fn.body) {
                        if (stmt->kind != piskra::StmtKind::Import || !stmt->reexport) continue;
                        auto tit = mods[i].importTargets.find(stmt->modPath);
                        if (tit == mods[i].importTargets.end()) continue;
                        const ModuleInfo& target = mods[tit->second];
                        for (const auto& pr : stmt->modNames) {
                            if (!target.native && !target.exports.count(pr.first)) continue;
                            if (directExports[i].count(pr.second))
                                throw piskra::CompileError(stmt->pos.str() + ": duplicate export '" + pr.second + "' in module '" + mods[i].display + "'", stmt->pos);
                            if (!mods[i].exports.count(pr.second)) {
                                mods[i].exports.insert(pr.second);
                                mods[i].exportOrder.push_back(pr.second);
                                changed = true;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    // Named imports are checked against the target's export list now.
    for (size_t i = 0; i < mods.size(); ++i) {
        if (mods[i].native) continue;
        for (const auto& fn : mods[i].program.funcs) {
            if (fn.name != "main") continue;
            for (const auto& stmt : fn.body) {
                if (stmt->kind != piskra::StmtKind::Import || stmt->modNames.empty()) continue;
                auto tit = mods[i].importTargets.find(stmt->modPath);
                if (tit == mods[i].importTargets.end()) continue;
                const ModuleInfo& target = mods[tit->second];
                if (target.native) continue; // native exports are known only at runtime
                for (const auto& pr : stmt->modNames) {
                    if (!target.exports.count(pr.first)) {
                        if (stmt->reexport)
                            throw piskra::CompileError(stmt->pos.str() + ": cannot re-export '" + pr.first + "': module '" + stmt->modPath + "' has no export '" + pr.first + "'", stmt->pos);
                        throw piskra::CompileError(stmt->pos.str() + ": module '" + stmt->modPath + "' has no export '" + pr.first + "'", stmt->pos);
                    }
                }
            }
            break;
        }
    }
    return mods;
}

std::string buildModuleGlue(const std::vector<ModuleInfo>& modules) {
    std::string data;
    int counter = 0;
    auto gstr = [&](const std::string& text) {
        std::string name = "$piskra_gstr" + std::to_string(counter++);
        data += "data " + name + " = { ";
        for (unsigned char c : text) data += "b " + std::to_string((unsigned int)c) + ", ";
        data += "b 0 }\n";
        return name;
    };
    std::string glue = "export function $piskra_modules_register() {\n@start\n";
    for (size_t i = 0; i < modules.size(); ++i) {
        const ModuleInfo& mi = modules[i];
        if (mi.builtin) continue; // the runtime registers built-ins itself
        std::string csv;
        for (size_t k = 0; k < mi.exportOrder.size(); ++k) { if (k) csv += ","; csv += mi.exportOrder[k]; }
        if (mi.shared) {
            glue += "\tcall $p_module_register_shared(l " + gstr(mi.key) + ", l " + gstr(mi.display) + ", l " + gstr(mi.path) + ", l " + gstr(mi.nativeSymbol) + ", l " + gstr(csv) + ")\n";
            continue;
        }
        std::string target = mi.native ? "$" + mi.nativeSymbol : "$piskra_modinit_" + std::to_string(i) + "_";
        glue += "\tcall $p_module_register(l " + gstr(mi.key) + ", l " + gstr(mi.display) + ", l " + target + ", l " + gstr(csv) + ", l " + (mi.native ? "1" : "0") + ")\n";
    }
    glue += "\tret\n}\n";
    return data + "\n" + glue;
}

int compile(const std::string& file, const std::string& outBin, const std::string& ssaFile, bool keepSsa) {
    if (!validateNativeTarget(false)) return 1;
    std::vector<ModuleInfo> modules;
    try {
        modules = buildModuleGraph(file);
    } catch (const piskra::CompileError& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    } catch (const std::exception&) {
        return 1;
    }
    if (modules.empty() || modules[0].native) {
        std::cerr << "error: entry file must be a .pis file\n";
        return 1;
    }
    bool hasImports = false;
    for (const auto& fn : modules[0].program.funcs) {
        if (fn.name != "main") continue;
        for (const auto& stmt : fn.body)
            if (stmt->kind == piskra::StmtKind::Import) hasImports = true;
        break;
    }
    if (modules.size() == 1 && !hasImports)
        return compileLegacyProgram(modules[0].program, outBin, ssaFile, keepSsa);

    // Multi-module build: semantic-check each Piskra module, generate one
    // IL file per module, compile native modules, and link everything once.
    for (auto& mi : modules) {
        if (mi.native || mi.builtin) continue;
        try {
            piskra::checkProgram(mi.program);
        } catch (const piskra::CompileError& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
    }
    std::string runtimeC = runtimeSource();
    std::string runtimeDir = pathDirOf(runtimeC);
    std::vector<std::string> asmFiles, extraObjects, cleanup;
    auto failWith = [&](const std::string& message) {
        std::cerr << "error: " << message << "\n";
        if (!keepSsa) for (const auto& f : cleanup) std::remove(f.c_str());
        return 1;
    };
    // The built-in `raw` module is implemented in C++ (runtime/raw_memory.cpp,
    // next to the runtime): compile and link it only when imported.
    bool wantRaw = false;
    bool wantFs = false;
    bool wantJson = false;
    bool wantRequests = false;
    bool wantCrypto = false;
    bool wantRegex = false;
    for (const auto& mi : modules) {
        if (mi.builtin && mi.key == "raw") wantRaw = true;
        if (mi.builtin && mi.key == "fs") wantFs = true;
        if (mi.builtin && mi.key == "json") wantJson = true;
        if (mi.builtin && mi.key == "requests") wantRequests = true;
        if (mi.builtin && mi.key == "crypto") wantCrypto = true;
        if (mi.builtin && mi.key == "regex") wantRegex = true;
    }
    bool wantJsonCore = wantJson || wantRequests;
    bool wantCxx = wantRaw || wantFs || wantJsonCore || wantRequests || wantCrypto || wantRegex;
    for (const auto& mi : modules) {
        if (mi.native && !mi.shared) {
            std::string ext = pathExtOf(mi.path);
            if (ext == ".cpp" || ext == ".cc") wantCxx = true;
        }
    }
    if (wantCxx) {
        if (targetWindows() && !hostWindows() && !std::getenv("CXX")) return failWith("Windows cross-compilation of modules requires CXX (e.g. MinGW-w64 g++ or Zig c++ with -target x86_64-windows-gnu)");
        std::ostringstream log;
        static const char *rawSources[] = {"raw_memory", "raw_os", "raw_fs", "raw_sync", "raw_net", "raw_ffi"};
        const int rawCount = wantRaw ? 6 : 0;
        for (int ri = 0; ri < rawCount; ri++) {
            const char *rawName = rawSources[ri];
            std::string rawObj = artifactName(std::string(rawName) + ".o");
            std::string cmd = cxxCompiler() + " -O2 -c " + shellQuote(runtimeDir + "/" + rawName + ".cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(rawObj);
            if (runCommand(cmd, log) != 0)
                return failWith("failed to compile built-in raw module\n" + log.str());
            extraObjects.push_back(rawObj);
            cleanup.push_back(rawObj);
        }
        if (wantFs) {
            std::string fsObj = artifactName("fs_module.o");
            std::string cmd = cxxCompiler() + " -O2 -c " + shellQuote(runtimeDir + "/fs_module.cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(fsObj);
            if (runCommand(cmd, log) != 0)
                return failWith("failed to compile built-in fs module\n" + log.str());
            extraObjects.push_back(fsObj);
            cleanup.push_back(fsObj);
        }
        if (wantJsonCore) {
            std::string yyObj = artifactName("yyjson.o");
            std::string yyCmd = cCompiler() + " -O3 -DNDEBUG -I" + shellQuote(runtimeDir + "/vendor/yyjson") + " -c " + shellQuote(runtimeDir + "/vendor/yyjson/yyjson.c") + " -o " + shellQuote(yyObj);
            if (runCommand(yyCmd, log) != 0)
                return failWith("failed to compile yyjson parser\n" + log.str());
            extraObjects.push_back(yyObj);
            cleanup.push_back(yyObj);
        }
        if (wantJson) {
            std::string jsonObj = artifactName("json_module.o");
            std::string jsonCmd = cxxCompiler() + " -O3 -DNDEBUG -c " + shellQuote(runtimeDir + "/json_module.cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(jsonObj);
            if (runCommand(jsonCmd, log) != 0)
                return failWith("failed to compile built-in json module\n" + log.str());
            extraObjects.push_back(jsonObj);
            cleanup.push_back(jsonObj);
        }
        if (wantRequests) {
            std::string reqObj = artifactName("requests_module.o");
            std::string reqCmd = cxxCompiler() + " -O3 -DNDEBUG -c " + shellQuote(runtimeDir + "/requests_module.cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(reqObj);
            if (runCommand(reqCmd, log) != 0)
                return failWith("failed to compile built-in requests module\n" + log.str());
            extraObjects.push_back(reqObj);
            cleanup.push_back(reqObj);
            // Low-level, dependency-free HTTP/1.1 engine that requests builds on.
            std::string hlObj = artifactName("http_lib.o");
            std::string hlCmd = cxxCompiler() + " -O3 -DNDEBUG -c " + shellQuote(runtimeDir + "/http_lib.cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(hlObj);
            if (runCommand(hlCmd, log) != 0)
                return failWith("failed to compile low-level http library\n" + log.str());
            extraObjects.push_back(hlObj);
            cleanup.push_back(hlObj);
        }
        if (wantCrypto) {
            std::string co = artifactName("crypto_module.o");
            std::string ccmd = cxxCompiler() + " -O3 -DNDEBUG -c " + shellQuote(runtimeDir + "/crypto_module.cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(co);
            if (runCommand(ccmd, log) != 0)
                return failWith("failed to compile built-in crypto module\n" + log.str());
            extraObjects.push_back(co);
            cleanup.push_back(co);
        }
        if (wantRegex) {
            std::string ro = artifactName("regex_module.o");
            std::string rcmd = cxxCompiler() + " -O3 -DNDEBUG -c " + shellQuote(runtimeDir + "/regex_module.cpp") + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(ro);
            if (runCommand(rcmd, log) != 0)
                return failWith("failed to compile built-in regex module\n" + log.str());
            extraObjects.push_back(ro);
            cleanup.push_back(ro);
        }
        // The final link runs under c++ (for raw_memory.o), which would
        // compile piskra_dynamic.c as C++; precompile it as C instead.
        std::string runtimeObj = artifactName("runtime.o");
        std::string builtinDefs;
        if (wantRaw) builtinDefs += " -DPISKRA_RAW_MEMORY";
        if (wantFs) builtinDefs += " -DPISKRA_FS_MODULE";
        if (wantJson) builtinDefs += " -DPISKRA_JSON_MODULE";
        if (wantRequests) builtinDefs += " -DPISKRA_REQUESTS_MODULE";
        if (wantCrypto) builtinDefs += " -DPISKRA_CRYPTO_MODULE";
        if (wantRegex) builtinDefs += " -DPISKRA_REGEX_MODULE";
        std::string cmd2 = cCompiler() + " -O2" + builtinDefs + " -c " + shellQuote(runtimeC) + " -o " + shellQuote(runtimeObj);
        if (runCommand(cmd2, log) != 0)
            return failWith("failed to compile runtime for raw module\n" + log.str());
        extraObjects.push_back(runtimeObj);
        cleanup.push_back(runtimeObj);
    }
    for (size_t i = 0; i < modules.size(); ++i) {
        ModuleInfo& mi = modules[i];
        if (mi.builtin) continue; // registered by the runtime itself (e.g. "math")
        if (mi.native) {
            if (mi.shared) continue; // dlopen'ed at first require; nothing to compile or link
            std::string ext = pathExtOf(mi.path);
            if (ext == ".cpp" || ext == ".cc" || ext == ".c") {
                std::string obj = artifactName("native_m" + std::to_string(i) + ".o");
                std::string compiler = ext == ".c" ? cCompiler() : cxxCompiler();
                std::string cmd = compiler + " -O2 -c " + shellQuote(mi.path) + " -I" + shellQuote(runtimeDir) + " -o " + shellQuote(obj);
                std::ostringstream log;
                if (runCommand(cmd, log) != 0)
                    return failWith("failed to compile native module '" + mi.display + "'\n" + log.str());
                extraObjects.push_back(obj);
                cleanup.push_back(obj);
            } else {
                extraObjects.push_back(mi.path);
            }
            continue;
        }
        piskra::DynamicCodegen codegen(mi.program);
        codegen.setModuleMode(std::to_string(i) + "_", mi.importKeys, i == 0, modules[0].key);
        std::string il = codegen.emitProgram();
        std::string ilFile = (i == 0 && !ssaFile.empty()) ? ssaFile : artifactName("program_m" + std::to_string(i) + ".ssa");
        std::string asmFile = ilFile + ".s";
        {
            std::ofstream out(ilFile);
            if (!out) return failWith("cannot write QBE IL file");
            out << il;
        }
        std::ostringstream qbeLog;
        std::string qbeCommand = shellQuote(findQbe()) + qbeTargetArgs() + " -o " + shellQuote(asmFile) + " " + shellQuote(ilFile);
        if (runCommand(qbeCommand, qbeLog) != 0)
            return failWith("QBE failed for module '" + mi.display + "'\n" + qbeLog.str());
        std::string asmError;
        if (!finalizeQbeAssembly(asmFile, asmError)) return failWith(asmError);
        asmFiles.push_back(asmFile);
        cleanup.push_back(ilFile);
        cleanup.push_back(asmFile);
    }
    {
        std::string glueFile = artifactName("modules.ssa");
        std::string glueAsm = glueFile + ".s";
        {
            std::ofstream out(glueFile);
            if (!out) return failWith("cannot write QBE IL file");
            out << buildModuleGlue(modules);
        }
        std::ostringstream qbeLog;
        std::string qbeCommand = shellQuote(findQbe()) + qbeTargetArgs() + " -o " + shellQuote(glueAsm) + " " + shellQuote(glueFile);
        if (runCommand(qbeCommand, qbeLog) != 0)
            return failWith("QBE failed for module glue\n" + qbeLog.str());
        std::string asmError;
        if (!finalizeQbeAssembly(glueAsm, asmError)) return failWith(asmError);
        asmFiles.push_back(glueAsm);
        cleanup.push_back(glueFile);
        cleanup.push_back(glueAsm);
    }
    std::ostringstream linkCommand;
    linkCommand << (wantCxx ? cxxCompiler() : cCompiler()) << qbeLinkArgs() << " -O2 -pthread";

    for (const auto& f : asmFiles) linkCommand << " " << shellQuote(f);
    for (const auto& f : extraObjects) linkCommand << " " << shellQuote(f);
    if (!wantCxx) linkCommand << " " << shellQuote(runtimeC);
    linkCommand << " -o " << shellQuote(outBin) << " -lm";
    if (!targetWindows()) linkCommand << " -ldl"; // dlopen for shared-library modules
    else {
        if (wantRaw || wantCrypto) linkCommand << " -lbcrypt";
        if (wantRaw || wantRequests) linkCommand << " -lws2_32";
    }
    {
        bool anyShared = false;
        for (const auto& mi : modules) if (mi.shared) { anyShared = true; break; }
        if (targetWindows()) {
            // Windows has no dlopen-against-the-exe: a module .dll imports the
            // runtime API from the host program through an import library.
            std::string implib = outBin;
            size_t slash = implib.find_last_of("/\\");
            implib = (slash == std::string::npos) ? "libpiskra.a" : implib.substr(0, slash + 1) + "libpiskra.a";
            linkCommand << " " << shellQuote("-Wl,--export-all-symbols,--out-implib," + implib);
        } else if (targetPlatform() == "macos") {
            if (anyShared) linkCommand << " -Wl,-export_dynamic";
        } else if (anyShared) linkCommand << " -Wl,--export-dynamic";
    }
    std::ostringstream linkLog;
    if (runCommand(linkCommand.str(), linkLog) != 0)
        return failWith("native link failed\n" + linkLog.str());
    if (!keepSsa) for (const auto& f : cleanup) std::remove(f.c_str());
    return 0;
}


int runAndCheck(const Args& args) {
    g_runOnHost = true;
    if (!validateNativeTarget(true)) return 1;
#if defined(_WIN32)
    std::string outName = artifactName("out.exe");
#else
    std::string outName = artifactName("out");
#endif
    if (compile(args.file, outName, args.ssaFile, false) != 0) return 1;
    // run
    std::string runCommandLine = shellQuote("./" + outName);
    for (const auto& a : args.programArgs) runCommandLine += " " + shellQuote(a);
    int status = std::system(runCommandLine.c_str());
    std::remove(outName.c_str());
#if !defined(_WIN32)
    if (status >= 0 && WIFEXITED(status)) return WEXITSTATUS(status);
#endif
    return (status == 0) ? 0 : 1;
}

void printUsage(const char* argv0) {
    std::cerr << "usage: " << argv0 << " <command> ...\n\n"
              << "  piskra compile <file.pis> [-o <bin>] [--ssa <ssa-out>] [--keep-ssa] [--platform <name>]\n"
              << "  piskra run <file.pis> [-- args...]  compile and run\n"
              << "  piskra check <file.pis>    parse + semantic check (no codegen)\n"
              << "  --platform <windows|linux|macos>  target platform for platform-specific\n"
              << "                             declarations (default: host OS)\n"
              << "  piskra help | --version\n"
              << "\n"
              << "QBE backend: built by `make qbe` or found via QBE_BIN.\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { printUsage(argv[0]); return 1; }
    Args args;
    args.mode = argv[1];
    if (args.mode == "help" || args.mode == "--help" || args.mode == "-h") { printUsage(argv[0]); return 0; }
    if (args.mode == "--version" || args.mode == "-v" || args.mode == "version") { std::cout << "piskra " << PISKRA_VERSION << "\n"; return 0; }
    // Pull --platform out of the remaining arguments (any position), so the
    // mode blocks below see a clean tail whose first element is the file.
    std::vector<std::string> tail;
    bool afterDashDash = false;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        if (afterDashDash) { args.programArgs.push_back(a); continue; }
        if (a == "--") { afterDashDash = true; continue; }
        std::string value;
        if (a == "--platform") {
            if (i + 1 >= argc) { std::cerr << "error: --platform requires a platform name (windows, linux, macos)\n"; return 1; }
            value = argv[++i];
        } else if (a.rfind("--platform=", 0) == 0) {
            value = a.substr(11);
        } else {
            tail.push_back(a);
            continue;
        }
        if (!piskra::isKnownPlatformName(value)) {
            std::cerr << "error: unknown platform '" << value << "' (expected one of: linux, macos, windows)\n";
            return 1;
        }
        g_targetPlatform = value;
    }
    if (args.mode == "compile") {
        if (tail.empty()) { std::cerr << "error: missing file\n"; printUsage(argv[0]); return 1; }
        args.file = tail[0];
        for (size_t i = 1; i < tail.size(); i++) {
            if (tail[i] == "-o" && i + 1 < tail.size()) args.out = tail[++i];
            else if (tail[i] == "--ssa" && i + 1 < tail.size()) args.ssaFile = tail[++i];
            else if (tail[i] == "--keep-ssa") args.keepSsa = true;
        }
        std::string out = args.out;
        if (out.empty()) {
            size_t pos = args.file.rfind(".pis");
            if (pos != std::string::npos && pos + 4 == args.file.size())
                out = args.file.substr(0, pos) + (targetWindows() ? ".exe" : ".out");
            else
                out = args.file + (targetWindows() ? ".exe" : ".out");
        }
        return compile(args.file, out, args.ssaFile, args.keepSsa);
    }
    if (args.mode == "run") {
        if (tail.empty()) { std::cerr << "error: missing file\n"; return 1; }
        args.file = tail[0];
        return runAndCheck(args);
    }
    if (args.mode == "check") {
        if (tail.empty()) { std::cerr << "error: missing file\n"; return 1; }
        args.file = tail[0];
        // Parse + semantic check of the entry file and its whole module
        // graph (missing modules / missing exports are errors here too).
        try {
            auto modules = buildModuleGraph(args.file);
            for (auto& mi : modules) {
                if (mi.native) continue;
                piskra::checkProgram(mi.program);
            }
            std::cout << "ok\n";
            return 0;
        } catch (const piskra::CompileError& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        } catch (const std::exception&) {
            return 1;
        }
    }
    printUsage(argv[0]);
    return 1;
}
