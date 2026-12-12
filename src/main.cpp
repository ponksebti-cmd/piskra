// Piskra compiler driver.
// Usage:
//   piskra compile <file.pis> [-o <bin>] [--ssa <file>] [--keep-ssa]
//   piskra run <file.pis>        (compile + run)
//   piskra check <file.pis>      (parse + typecheck only)
//   piskra help
#include "codegen.h"
#include "dynamic_codegen.h"
#include "lexer.h"
#include "parser.h"
#include "typecheck.h"
#include "util.h"

#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace {

struct Args {
    std::string mode;     // compile | run | check | help
    std::string file;
    std::string out;      // output binary
    std::string ssaFile;  // optional ssa output
    bool keepPhes = false;
};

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
    // anywhere (e.g. tests run from another working directory).
#ifdef __APPLE__
    uint32_t pathSize = 0;
    _NSGetExecutablePath(nullptr, &pathSize);
    std::vector<char> macPath(pathSize + 1, '\0');
    if (_NSGetExecutablePath(macPath.data(), &pathSize) == 0) {
        std::string path(macPath.data());
        size_t slash = path.rfind('/');
        if (slash != std::string::npos) return path.substr(0, slash);
    }
#endif
    char buf[4096] = {0};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        std::string p(buf);
        size_t slash = p.rfind('/');
        if (slash != std::string::npos) return p.substr(0, slash);
    }
    return ".";
}

std::string findQbe() {
    // explicit env var
    const char* env = std::getenv("QBE_BIN");
    if (env && *env) return env;
    // built in repo (relative to the piskra binary)
    std::string repoQbe = executableDir() + "/.qbe-build/qbe/qbe";
    std::ifstream check(repoQbe);
    if (check.good()) return repoQbe;
    // built in repo (relative to cwd)
    std::ifstream check2(".qbe-build/qbe/qbe");
    if (check2.good()) return ".qbe-build/qbe/qbe";
    // system path
    return "qbe";
}

std::string cCompiler() {
    const char* configured = std::getenv("CC");
    return configured && *configured ? configured : "cc";
}

std::string qbeTargetArgs() {
#ifdef __APPLE__
    // This QBE version emits Mach-O-compatible code for amd64. Its arm64
    // emitter still uses ELF-style ADRP relocations, which Apple rejects.
    return " -t amd64_sysv -G m";
#else
    return "";
#endif
}

std::string qbeLinkArgs() {
#ifdef __APPLE__
    // Keep the linker/runtime ABI consistent with QBE's supported Mach-O target.
    return " -arch x86_64";
#else
    return "";
#endif
}

std::string runtimeCPath() {
    std::string repoPath = executableDir() + "/runtime/piskra_runtime.c";
    std::ifstream check(repoPath);
    if (check.good()) return repoPath;
    return "runtime/piskra_runtime.c";
}

std::string shellQuote(const std::string& value) {
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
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
    if (WEXITSTATUS(status) != 0) return WEXITSTATUS(status);
    return 0;
}

int compile(const std::string& file, const std::string& outBin, const std::string& ssaFile, bool keepSsa) {
    // 1. read
    std::string source;
    try {
        source = slurp(file);
    } catch (const std::exception&) {
        return 1;
    }

    // 2. lex + parse
    piskra::Program program;
    try {
        auto tokens = piskra::lex(source, file);
        piskra::Parser parser(tokens, file);
        program = parser.parseProgram();
    } catch (const piskra::CompileError& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    // Dynamic programs lower to QBE IL and use the same QBE native backend
    // as typed programs. The tagged-value runtime is C, linked after QBE emits
    // assembly; no generated-C compiler path is used for program code.
    if (program.dynamicMode) {
        piskra::DynamicCodegen dynamicCodegen(program);
        std::string il = dynamicCodegen.emitProgram();
        std::string ilFile = ssaFile.empty() ? "piskra_program.ssa" : ssaFile;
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
        std::string runtimeC = executableDir() + "/runtime/piskra_dynamic.c";
        std::ifstream runtimeCheck(runtimeC);
        if (!runtimeCheck.good()) runtimeC = "runtime/piskra_dynamic.c";
        std::ostringstream linkLog;
        std::string linkCommand = shellQuote(cCompiler()) + qbeLinkArgs() + " -O2 " + shellQuote(asmFile) + " " + shellQuote(runtimeC) + " -o " + shellQuote(outBin);
        int linkStatus = runCommand(linkCommand, linkLog);
        if (linkStatus != 0) {
            if (!keepSsa) { std::remove(ilFile.c_str()); std::remove(asmFile.c_str()); }
            std::cerr << "error: dynamic native link failed\n" << linkLog.str() << "\n";
            return 1;
        }
        if (!keepSsa) { std::remove(ilFile.c_str()); std::remove(asmFile.c_str()); }
        return 0;
    }

    // 3. type check
    auto returnTypes = std::map<std::string, piskra::Type>();
    auto paramTypes = std::map<std::string, std::vector<piskra::Type>>();
    try {
        piskra::TypeChecker checker(program);
        checker.check();
        returnTypes = checker.resolvedReturnTypes;
        paramTypes = checker.resolvedParamTypes;
    } catch (const piskra::CompileError& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    // 4. codegen
    piskra::Codegen codegen(program, returnTypes, paramTypes);
    std::string ssa;
    try {
        ssa = codegen.emitProgram();
    } catch (const piskra::CompileError& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    // 5. write ssa
    std::string ssaPath = ssaFile.empty() ? "piskra_program.ssa" : ssaFile;
    std::ofstream ssaOut(ssaPath);
    ssaOut << ssa;
    ssaOut.close();



    // 6. QBE
    std::string qbe = findQbe();
    std::string saFile = ssaPath + ".s";
    std::string qbeCmd = shellQuote(qbe) + qbeTargetArgs() + " -o " + shellQuote(saFile) + " " + shellQuote(ssaPath);
    std::ostringstream log;
    int qbeStatus = runCommand(qbeCmd, log);
    if (qbeStatus != 0) {
        std::cerr << "error: qbe failed\n" << log.str() << "\n";
        return 1;
    }
    // parse qbe's .s from file (stdout empty)
    std::ifstream sIn(saFile);
    if (!sIn) { std::cerr << "error: qbe failed\n"; return 1; }

    // 7. link with C runtime
    std::string runtimeC = runtimeCPath();
    std::string linkCmd = shellQuote(cCompiler()) + qbeLinkArgs() + " -O2 " + shellQuote(saFile) + " " + shellQuote(runtimeC) + " -o " + shellQuote(outBin);
    std::ostringstream linkLog;
    int linkStatus = runCommand(linkCmd, linkLog);
    if (linkStatus != 0) {
        std::cerr << "error: link failed\n" << linkLog.str() << "\n";
        return 1;
    }

    // cleanup ssa temp (keep .ssa/.s/main.s on disk if --keep-ssa)
    if (!keepSsa) {
        std::ofstream trash;
        (void)trash;
        std::remove(saFile.c_str());
        std::remove(ssaPath.c_str());
    }

    return 0;
}

int runAndCheck(const Args& args) {
    if (compile(args.file, "piskra_out", args.ssaFile, false) != 0) return 1;
    // run
    int status = std::system("./piskra_out");
    return (status == 0) ? 0 : 1;
}

void printUsage(const char* argv0) {
    std::cerr << "usage: " << argv0 << " <command> ...\n\n"
              << "  piskra compile <file.pis> [-o <bin>] [--ssa <ssa-out>] [--keep-ssa]\n"
              << "  piskra run <file.pis>      compile and run\n"
              << "  piskra check <file.pis>    parse + typecheck only\n"
              << "  piskra help\n"
              << "\n"
              << "QBE backend: built by `make qbe` or found via QBE_BIN.\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { printUsage(argv[0]); return 1; }
    Args args;
    args.mode = argv[1];
    if (args.mode == "help" || args.mode == "--help" || args.mode == "-h") { printUsage(argv[0]); return 0; }
    if (args.mode == "compile") {
        if (argc < 3) { std::cerr << "error: missing file\n"; printUsage(argv[0]); return 1; }
        args.file = argv[2];
        for (int i = 3; i < argc; i++) {
            if (std::string(argv[i]) == "-o" && i + 1 < argc) args.out = argv[++i];
            else if (std::string(argv[i]) == "--ssa" && i + 1 < argc) args.ssaFile = argv[++i];
            else if (std::string(argv[i]) == "--keep-ssa") args.keepPhes = true;
        }
        std::string out = args.out;
        if (out.empty()) {
            size_t pos = args.file.rfind(".pis");
            if (pos != std::string::npos && pos + 4 == args.file.size())
                out = args.file.substr(0, pos) + ".out";           // strip ".pis"
            else
                out = args.file + ".out";
        }
        return compile(args.file, out, args.ssaFile, args.keepPhes);
    }
    if (args.mode == "run") {
        if (argc < 3) { std::cerr << "error: missing file\n"; return 1; }
        args.file = argv[2];
        return runAndCheck(args);
    }
    if (args.mode == "check") {
        if (argc < 3) { std::cerr << "error: missing file\n"; return 1; }
        // parse + typecheck only
        try {
            auto tokens = piskra::lex(slurp(argv[2]), argv[2]);
            piskra::Parser parser(tokens, argv[2]);
            auto program = parser.parseProgram();
            if (!program.dynamicMode) {
                piskra::TypeChecker checker(program);
                checker.check();
            }
            std::cout << "ok\n";
            return 0;
        } catch (const piskra::CompileError& e) {
            std::cerr << "error: " << e.what() << "\n";
            return 1;
        }
    }
    printUsage(argv[0]);
    return 1;
}
