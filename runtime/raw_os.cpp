// raw.os — environment, command line, clock, processes, terminal.
// The low-level operating-system surface that Piskra programs otherwise
// cannot reach. Handles are plain ints (pids, fds); failures raise
// catchable errors, except predicates (kill) which return false.

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <cerrno>
#include <ctime>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#if !RAW_WINDOWS
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
extern char **environ;
#else
#include <conio.h>
#include <process.h>
#include <windows.h>
#endif

namespace {

using rawi::deref;

std::string errStr(int e) { return std::strerror(e); }

void needStr2(PValue **a, int64_t n, int64_t i, std::string &out, const char *msg) {
    const char *d; size_t len;
    if (!rawi::strArg(a, n, i, &d, &len)) rawi::fail(P_ERR_TYPE, msg);
    out.assign(d, len);
}

double wallNow() {
#if RAW_WINDOWS
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    const unsigned long long epochDelta = 116444736000000000ULL; // 100-ns between 1601 and 1970
    if (t < epochDelta) return 0.0;
    return (double)(t - epochDelta) / 1e7;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

double monoNow() {
#if RAW_WINDOWS
    static const long long freq = [] {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (long long)f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return freq > 0 ? (double)c.QuadPart / (double)freq : 0.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

// ---- environment ----

PValue *bi_getenv(PEnv *, int64_t n, PValue **a) {
    std::string name;
    needStr2(a, n, 0, name, "raw.os.getenv: expects a variable name");
#if RAW_WINDOWS
    char *buf = nullptr;
    size_t sz = 0;
    if (_dupenv_s(&buf, &sz, name.c_str()) != 0 || !buf) return p_nil();
    std::string val(buf);
    free(buf);
    return rawi::makeStr(val);
#else
    const char *v = std::getenv(name.c_str());
    return v ? p_string(v) : p_nil();
#endif
}

PValue *bi_setenv(PEnv *, int64_t n, PValue **a) {
    std::string name, val;
    needStr2(a, n, 0, name, "raw.os.setenv: expects (name, value)");
    needStr2(a, n, 1, val, "raw.os.setenv: expects (name, value)");
#if RAW_WINDOWS
    _putenv_s(name.c_str(), val.c_str());
#else
    setenv(name.c_str(), val.c_str(), 1);
#endif
    return p_nil();
}

PValue *bi_unsetenv(PEnv *, int64_t n, PValue **a) {
    std::string name;
    needStr2(a, n, 0, name, "raw.os.unsetenv: expects a variable name");
#if RAW_WINDOWS
    _putenv_s(name.c_str(), "");
#else
    unsetenv(name.c_str());
#endif
    return p_nil();
}

PValue *bi_environ(PEnv *, int64_t, PValue **) {
    PValue *map = p_map();
#if RAW_WINDOWS
    char *block = GetEnvironmentStringsA();
    if (block) {
        for (const char *p = block; *p; p += std::strlen(p) + 1) {
            const char *eq = std::strchr(p, '=');
            if (eq && eq != p) {
                std::string k(p, (size_t)(eq - p)), v(eq + 1);
                p_index_set_string(map, k.c_str(), rawi::makeStr(v));
            }
        }
        FreeEnvironmentStringsA(block);
    }
#else
    if (environ) {
        for (char **p = environ; *p; p++) {
            const char *eq = std::strchr(*p, '=');
            if (eq && eq != *p) {
                std::string k(*p, (size_t)(eq - *p)), v(eq + 1);
                p_index_set_string(map, k.c_str(), rawi::makeStr(v));
            }
        }
    }
#endif
    return map;
}

PValue *bi_args(PEnv *, int64_t, PValue **) { return p_program_argv_list(); }

// ---- identity / system info ----

PValue *bi_pid(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    return p_int((long long)GetCurrentProcessId());
#else
    return p_int((long long)getpid());
#endif
}

PValue *bi_ppid(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    // Walk the process snapshot to find our parent.
    DWORD pid = GetCurrentProcessId(), ppid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32 pe;
        pe.dwSize = sizeof(pe);
        if (Process32First(snap, &pe)) {
            do {
                if (pe.th32ProcessID == pid) { ppid = pe.th32ParentProcessID; break; }
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
    }
    return p_int((long long)ppid);
#else
    return p_int((long long)getppid());
#endif
}

PValue *bi_hostname(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    char buf[256];
    DWORD sz = sizeof(buf);
    return p_string(GetComputerNameA(buf, &sz) ? buf : "");
#else
    char buf[256];
    return p_string(gethostname(buf, sizeof(buf)) == 0 ? buf : "");
#endif
}

PValue *bi_cpuCount(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return p_int((long long)si.dwNumberOfProcessors);
#else
    int64_t c = sysconf(_SC_NPROCESSORS_ONLN);
    return p_int((long long)(c > 0 ? c : 1));
#endif
}

PValue *bi_osName(PEnv *, int64_t, PValue **) {
#if defined(_WIN32)
    return p_string("windows");
#elif defined(__APPLE__)
    return p_string("macos");
#else
    return p_string("linux");
#endif
}

PValue *bi_archName(PEnv *, int64_t, PValue **) {
#if defined(__x86_64__) || defined(_M_X64)
    return p_string("x86_64");
#elif defined(__aarch64__) || defined(_M_ARM64)
    return p_string("aarch64");
#elif defined(__i386__) || defined(_M_IX86)
    return p_string("x86");
#else
    return p_string("unknown");
#endif
}

// ---- time ----

PValue *bi_timeWall(PEnv *, int64_t, PValue **) { return p_float(wallNow()); }
PValue *bi_timeMono(PEnv *, int64_t, PValue **) { return p_float(monoNow()); }

PValue *bi_strftime(PEnv *, int64_t n, PValue **a) {
    std::string fmt;
    needStr2(a, n, 0, fmt, "raw.os.strftime: expects (format[, epoch])");
    double e;
    if (n > 1 && rawi::numArg(a, n, 1, e)) { /* ok */ } else e = wallNow();
    time_t t = (time_t)e;
    struct tm tmv;
#if RAW_WINDOWS
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[512];
    size_t r = std::strftime(buf, sizeof(buf), fmt.c_str(), &tmv);
    if (r == 0) { // result too large: retry bigger
        std::vector<char> big(8192);
        r = std::strftime(big.data(), big.size(), fmt.c_str(), &tmv);
        if (r == 0) rawi::fail(P_ERR_TYPE, "raw.os.strftime: result too large (or empty format)");
        return p_string_len(big.data(), (int64_t)r);
    }
    return p_string_len(buf, (int64_t)r);
}

PValue *timeMap(PValue **a, int64_t n, bool utc) {
    double e;
    if (n > 0 && rawi::numArg(a, n, 0, e)) { /* ok */ } else e = wallNow();
    time_t t = (time_t)e;
    struct tm tmv;
#if RAW_WINDOWS
    if (utc) gmtime_s(&tmv, &t); else localtime_s(&tmv, &t);
#else
    if (utc) gmtime_r(&t, &tmv); else localtime_r(&t, &tmv);
#endif
    PValue *map = p_map();
    p_index_set_string(map, "year", p_int((long long)tmv.tm_year + 1900));
    p_index_set_string(map, "month", p_int((long long)tmv.tm_mon + 1));
    p_index_set_string(map, "day", p_int((long long)tmv.tm_mday));
    p_index_set_string(map, "hour", p_int((long long)tmv.tm_hour));
    p_index_set_string(map, "minute", p_int((long long)tmv.tm_min));
    p_index_set_string(map, "second", p_int((long long)tmv.tm_sec));
    p_index_set_string(map, "wday", p_int((long long)tmv.tm_wday)); // 0 = Sunday
    p_index_set_string(map, "yday", p_int((long long)tmv.tm_yday)); // 0-based
    return map;
}

PValue *bi_localtime(PEnv *, int64_t n, PValue **a) { return timeMap(a, n, false); }
PValue *bi_gmtime(PEnv *, int64_t n, PValue **a) { return timeMap(a, n, true); }

// ---- processes ----

std::vector<std::string> argvList(PValue **a, int64_t n, const char *fn) {
    PValue *lst = n > 0 ? deref(a[0]) : nullptr;
    int64_t len = rawi::listLen(lst);
    if (len < 1) {
        rawi::fail(P_ERR_TYPE, (std::string("raw.os.") + fn + ": expects a non-empty argv list").c_str());
    }
    std::vector<std::string> out;
    for (int64_t i = 0; i < len; i++) {
        std::string s;
        if (!rawi::listStrArg(lst, i, s))
            rawi::fail(P_ERR_TYPE, (std::string("raw.os.") + fn + ": argv entries must be strings").c_str());
        out.push_back(s);
    }
    return out;
}

PValue *statusMap(long long code, long long signal) {
    PValue *map = p_map();
    p_index_set_string(map, "code", p_int(code));
    p_index_set_string(map, "signal", p_int(signal));
    return map;
}

PValue *bi_spawn(PEnv *, int64_t n, PValue **a) {
    std::vector<std::string> args = argvList(a, n, "spawn");
    std::vector<char *> ptrs;
    for (auto &s : args) ptrs.push_back(s.data());
    ptrs.push_back(nullptr);
#if RAW_WINDOWS
    intptr_t pid = _spawnvp(_P_NOWAIT, args[0].c_str(), (const char *const *)ptrs.data());
    if (pid < 0)
        rawi::fail(P_ERR_IO, (std::string("raw.os.launch: cannot start '") + args[0] + "': " + errStr(errno)).c_str());
    return p_int((long long)pid);
#else
    pid_t pid = fork();
    if (pid < 0)
        rawi::fail(P_ERR_IO, (std::string("raw.os.launch: fork failed: ") + errStr(errno)).c_str());
    if (pid == 0) {
        execvp(ptrs[0], ptrs.data());
        _exit(127);
    }
    return p_int((long long)pid);
#endif
}

PValue *bi_wait(PEnv *, int64_t n, PValue **a) {
    long long pid;
    if (!rawi::intArg(a, n, 0, pid))
        rawi::fail(P_ERR_TYPE, "raw.os.waitPid: expects a pid");
#if RAW_WINDOWS
    int status = 0;
    errno_t e = _cwait(&status, (int)pid, _WAIT_CHILDREN);
    (void)e;
    if (errno == ECHILD)
        rawi::fail(P_ERR_IO, "raw.os.waitPid: no such child process");
    return statusMap((long long)((status >> 8) & 0xFF), 0);
#else
    int st = 0;
    pid_t r;
    do { r = waitpid((pid_t)pid, &st, 0); } while (r < 0 && errno == EINTR);
    if (r < 0)
        rawi::fail(P_ERR_IO, (std::string("raw.os.waitPid: ") + errStr(errno)).c_str());
    if (WIFEXITED(st)) return statusMap((long long)WEXITSTATUS(st), 0);
    if (WIFSIGNALED(st)) return statusMap(-1, (long long)WTERMSIG(st));
    return statusMap(-1, 0);
#endif
}

PValue *bi_run(PEnv *, int64_t n, PValue **a) {
    std::vector<std::string> args = argvList(a, n, "run");
#if RAW_WINDOWS
    std::string cmd;
    for (auto &s : args) {
        if (!cmd.empty()) cmd.push_back(' ');
        if (s.find_first_of(" \t\"") == std::string::npos) cmd += s;
        else {
            cmd.push_back('"');
            for (char c : s) { if (c == '"') cmd += "\\\""; else cmd.push_back(c); }
            cmd.push_back('"');
        }
    }
    FILE *pipe = _popen(cmd.c_str(), "r");
    if (!pipe)
        rawi::fail(P_ERR_IO, (std::string("raw.os.run: cannot start process: ") + errStr(errno)).c_str());
    std::string out;
    char buf[8192];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), pipe)) > 0) out.append(buf, r);
    int st = _pclose(pipe);
    PValue *map = statusMap((long long)st, 0);
    p_index_set_string(map, "out", rawi::makeStr(out));
    return map;
#else
    std::vector<char *> ptrs;
    for (auto &s : args) ptrs.push_back(s.data());
    ptrs.push_back(nullptr);
    int fds[2];
    if (pipe(fds) != 0)
        rawi::fail(P_ERR_IO, (std::string("raw.os.run: pipe failed: ") + errStr(errno)).c_str());
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]); close(fds[1]);
        rawi::fail(P_ERR_IO, (std::string("raw.os.run: fork failed: ") + errStr(errno)).c_str());
    }
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        execvp(ptrs[0], ptrs.data());
        _exit(127);
    }
    close(fds[1]);
    std::string out;
    char buf[8192];
    ssize_t r;
    while ((r = read(fds[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)r);
    close(fds[0]);
    int st = 0;
    pid_t w;
    do { w = waitpid(pid, &st, 0); } while (w < 0 && errno == EINTR);
    long long code = -1, signal = 0;
    if (w > 0 && WIFEXITED(st)) code = WEXITSTATUS(st);
    if (w > 0 && WIFSIGNALED(st)) signal = WTERMSIG(st);
    PValue *map = statusMap(code, signal);
    p_index_set_string(map, "out", rawi::makeStr(out));
    return map;
#endif
}

PValue *bi_system(PEnv *, int64_t n, PValue **a) {
    std::string cmd;
    needStr2(a, n, 0, cmd, "raw.os.system: expects a command string");
    int st = std::system(cmd.c_str());
#if RAW_WINDOWS
    if (st == -1) return statusMap(-1, 0);
    return statusMap((long long)st, 0);
#else
    if (st == -1) return statusMap(-1, 0);
    if (WIFEXITED(st)) return statusMap((long long)WEXITSTATUS(st), 0);
    if (WIFSIGNALED(st)) return statusMap(-1, (long long)WTERMSIG(st));
    return statusMap(-1, 0);
#endif
}

PValue *bi_kill(PEnv *, int64_t n, PValue **a) {
    long long pid, sig;
    if (!rawi::intArg(a, n, 0, pid) || !rawi::intArg(a, n, 1, sig))
        rawi::fail(P_ERR_TYPE, "raw.os.kill: expects (pid, signal)");
#if RAW_WINDOWS
    if (sig != 15 && sig != 9) return p_bool(0);
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
    if (!h) return p_bool(0);
    BOOL ok = TerminateProcess(h, (UINT)sig);
    CloseHandle(h);
    return p_bool(ok ? 1 : 0);
#else
    return p_bool(kill((pid_t)pid, (int)sig) == 0 ? 1 : 0);
#endif
}

// ---- terminal ----

PValue *bi_isatty(PEnv *, int64_t n, PValue **a) {
    long long fd;
    if (!rawi::intArg(a, n, 0, fd))
        rawi::fail(P_ERR_TYPE, "raw.os.isatty: expects a file descriptor");
#if RAW_WINDOWS
    return p_bool(_isatty((int)fd) ? 1 : 0);
#else
    return p_bool(isatty((int)fd) ? 1 : 0);
#endif
}

PValue *bi_winsize(PEnv *, int64_t, PValue **) {
    long long cols = 0, rows = 0;
#if RAW_WINDOWS
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &csbi)) {
        cols = (long long)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
        rows = (long long)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    }
    if (cols <= 0) { cols = 80; rows = 24; }
#else
    for (int fd = 1; fd >= 0 && cols == 0; fd--) {
        struct winsize ws;
        if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
            cols = ws.ws_col;
            rows = ws.ws_row;
        }
    }
#endif
    PValue *map = p_map();
    p_index_set_string(map, "cols", p_int(cols));
    p_index_set_string(map, "rows", p_int(rows));
    return map;
}

#if !RAW_WINDOWS
std::map<int, struct termios> g_savedTerms;

void applyRaw(int fd, struct termios &old) {
    struct termios raw = old;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &raw);
}
#endif

PValue *bi_setRaw(PEnv *, int64_t n, PValue **a) {
    long long fd;
    if (!rawi::intArg(a, n, 0, fd))
        rawi::fail(P_ERR_TYPE, "raw.os.setRaw: expects a file descriptor");
#if RAW_WINDOWS
    HANDLE h = (fd == 1) ? GetStdHandle(STD_OUTPUT_HANDLE)
                 : (fd == 2) ? GetStdHandle(STD_ERROR_HANDLE)
                             : GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode))
        rawi::fail(P_ERR_TYPE, "raw.os.setRaw: fd is not a console");
    // Stored (mode+1) in a side table is overkill; restore() re-enables echo+line input.
    DWORD raw = mode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
    if (!SetConsoleMode(h, raw))
        rawi::fail(P_ERR_TYPE, "raw.os.setRaw: SetConsoleMode failed");
#else
    struct termios old;
    if (tcgetattr((int)fd, &old) != 0)
        rawi::fail(P_ERR_TYPE, "raw.os.setRaw: fd is not a terminal");
    g_savedTerms[(int)fd] = old;
    applyRaw((int)fd, old);
#endif
    return p_nil();
}

PValue *bi_restore(PEnv *, int64_t n, PValue **a) {
    long long fd;
    if (!rawi::intArg(a, n, 0, fd))
        rawi::fail(P_ERR_TYPE, "raw.os.restore: expects a file descriptor");
#if RAW_WINDOWS
    HANDLE h = (fd == 1) ? GetStdHandle(STD_OUTPUT_HANDLE)
                 : (fd == 2) ? GetStdHandle(STD_ERROR_HANDLE)
                             : GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode))
        SetConsoleMode(h, mode | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
#else
    auto it = g_savedTerms.find((int)fd);
    if (it != g_savedTerms.end()) {
        tcsetattr((int)fd, TCSANOW, &it->second);
        g_savedTerms.erase(it);
    }
#endif
    return p_nil();
}

PValue *bi_getch(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    return p_int((long long)_getch());
#else
    struct termios old;
    bool tweaked = false;
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0) {
        applyRaw(STDIN_FILENO, old);
        tweaked = true;
    }
    unsigned char c = 0;
    ssize_t r = read(STDIN_FILENO, &c, 1);
    if (tweaked) tcsetattr(STDIN_FILENO, TCSANOW, &old);
    if (r <= 0) return p_int(-1);
    return p_int((long long)c);
#endif
}

} // namespace

void raw_os_define(PEnv *env) {
    PValue *os = p_map();
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(os, name, p_function(fn, env, "", params, 0, 0));
    };
    def("getenv", bi_getenv, 1);
    def("setenv", bi_setenv, 2);
    def("unsetenv", bi_unsetenv, 1);
    def("environ", bi_environ, 0);
    def("args", bi_args, 0);
    def("pid", bi_pid, 0);
    def("ppid", bi_ppid, 0);
    def("hostname", bi_hostname, 0);
    def("cpuCount", bi_cpuCount, 0);
    def("osName", bi_osName, 0);
    def("archName", bi_archName, 0);
    def("timeWall", bi_timeWall, 0);
    def("timeMono", bi_timeMono, 0);
    def("strftime", bi_strftime, 2);
    def("localtime", bi_localtime, 1);
    def("gmtime", bi_gmtime, 1);
    def("launch", bi_spawn, 1);
    def("waitPid", bi_wait, 1);
    def("run", bi_run, 1);
    def("system", bi_system, 1);
    def("kill", bi_kill, 2);
    def("isatty", bi_isatty, 1);
    def("winsize", bi_winsize, 0);
    def("setRaw", bi_setRaw, 1);
    def("restore", bi_restore, 1);
    def("getch", bi_getch, 0);
    p_index_set_string(os, "STDIN", p_int(0));
    p_index_set_string(os, "STDOUT", p_int(1));
    p_index_set_string(os, "STDERR", p_int(2));
    p_index_set_string(os, "SIGHUP", p_int(1));
    p_index_set_string(os, "SIGINT", p_int(2));
    p_index_set_string(os, "SIGQUIT", p_int(3));
    p_index_set_string(os, "SIGILL", p_int(4));
    p_index_set_string(os, "SIGABRT", p_int(6));
    p_index_set_string(os, "SIGKILL", p_int(9));
    p_index_set_string(os, "SIGTERM", p_int(15));
    p_env_define(env, "os", os);
}
