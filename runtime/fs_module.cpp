// fs — beginner-friendly filesystem module (built-in, C++).
//
// The high-level sibling of raw.fs: path-based functions instead of
// handles, whole-file and line-oriented text I/O, friendly defaults
// (writeFile creates parent directories, mkdir is recursive), failures
// throw catchable errors naming the path. open() returns a File object
// (a map whose methods close over the file state, with an onString
// metatable hook). readJson/writeJson convert between files and Piskra
// values (maps/lists/strings/numbers/bools/nil).
//
// Linked into a program only when it imports "fs" (PISKRA_FS_MODULE),
// like the raw module. Ownership discipline matches raw_*: return values
// are own()-registered; temporaries are balanced by mark/pop at callers.

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>

#if !RAW_WINDOWS
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

namespace {

using rawi::deref;
namespace fsys = std::filesystem;

std::mutex g_mutex;
std::unordered_map<long long, FILE *> g_files;
long long g_nextHandle = 1;

std::string errStr(int e) { return std::strerror(e); }

[[noreturn]] void failIo(const char *fn, const std::string &what) {
    rawi::fail(P_ERR_IO, (std::string("fs.") + fn + ": " + what + ": " + errStr(errno)).c_str());
}

[[noreturn]] void failMsg(const char *fn, const std::string &what) {
    rawi::fail(P_ERR_IO, (std::string("fs.") + fn + ": " + what).c_str());
}

void needStr(PValue **a, int64_t n, int64_t i, std::string &out, const char *fn) {
    const char *d; size_t len;
    if (!rawi::strArg(a, n, i, &d, &len))
        rawi::fail(P_ERR_TYPE, (std::string("fs.") + fn + ": expects a path string").c_str());
    out.assign(d, len);
}

// ---------- stat ----------

struct StatInfo {
    bool exists = false;
    bool isDir = false;
    bool isFile = false;
    long long size = 0;
    long long mtime = 0;
};

StatInfo statPath(const std::string &path) {
    StatInfo si;
#if RAW_WINDOWS
    struct _stat64 st;
    if (_stat64(path.c_str(), &st) != 0) return si;
    si.exists = true;
    si.isDir = (st.st_mode & _S_IFDIR) != 0;
    si.isFile = (st.st_mode & _S_IFREG) != 0;
    si.size = (long long)st.st_size;
    si.mtime = (long long)st.st_mtime;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return si;
    si.exists = true;
    si.isDir = S_ISDIR(st.st_mode);
    si.isFile = S_ISREG(st.st_mode);
    si.size = (long long)st.st_size;
    si.mtime = (long long)st.st_mtime;
#endif
    return si;
}

// ---------- paths (same semantics as raw.fs) ----------

bool isSep(char c) {
#if RAW_WINDOWS
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

bool isAbsolute(const std::string &p) {
    if (!p.empty() && isSep(p[0])) return true;
#if RAW_WINDOWS
    if (p.size() > 1 && p[1] == ':') return true;
#endif
    return false;
}

std::string normPath(const std::string &path) {
    bool abs = isAbsolute(path);
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < path.size()) {
        if (isSep(path[i])) { i++; continue; }
        size_t j = i;
        while (j < path.size() && !isSep(path[j])) j++;
        std::string seg = path.substr(i, j - i);
        if (seg == ".") {
        } else if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") parts.pop_back();
            else if (!abs) parts.push_back("..");
        } else if (!seg.empty()) {
            parts.push_back(seg);
        }
        i = j;
    }
    std::string out = abs ? "/" : "";
#if RAW_WINDOWS
    if (abs && path.size() > 1 && path[1] == ':') out = path.substr(0, 2) + "/";
#endif
    for (size_t k = 0; k < parts.size(); k++) {
        if (k) out.push_back('/');
        out += parts[k];
    }
    if (out.empty()) return ".";
    return out;
}

std::string baseNameOf(const std::string &path) {
    size_t end = path.size();
    while (end > 0 && isSep(path[end - 1])) end--;
    size_t start = end;
    while (start > 0 && !isSep(path[start - 1])) start--;
    return path.substr(start, end - start);
}

std::string dirNameOf(const std::string &path) {
    size_t end = path.size();
    while (end > 0 && isSep(path[end - 1])) end--;
    size_t i = end;
    while (i > 0 && !isSep(path[i - 1])) i--;
    if (i == 0) return "";
    std::string dir = path.substr(0, i - 1);
    return dir.empty() ? "/" : dir;
}

std::string extOf(const std::string &path) {
    std::string base = baseNameOf(path);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return "";
    return base.substr(dot);
}

std::string getCwd() {
#if RAW_WINDOWS
    char buf[1024];
    if (!_getcwd(buf, sizeof(buf))) failIo("cwd", "getcwd failed");
    return buf;
#else
    char buf[4096];
    if (!getcwd(buf, sizeof(buf))) failIo("cwd", "getcwd failed");
    return buf;
#endif
}

bool mkdirOne(const std::string &path) {
#if RAW_WINDOWS
    return _mkdir(path.c_str()) == 0;
#else
    return mkdir(path.c_str(), 0777) == 0;
#endif
}

bool mkdirP(const std::string &path) {
    if (path.empty()) return false;
    std::string cur;
    size_t i = 0;
    if (!path.empty() && (path[0] == '/' || path[0] == '\\')) { cur = path.substr(0, 1); i = 1; }
#if RAW_WINDOWS
    else if (path.size() > 1 && path[1] == ':') { cur = path.substr(0, 2); i = 2; }
#endif
    while (i <= path.size()) {
        size_t j = path.find_first_of("/\\", i);
        std::string part = path.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (!part.empty() && part != ".") {
            if (!cur.empty() && cur.back() != '/' && cur.back() != '\\') cur.push_back('/');
            cur += part;
            if (!mkdirOne(cur) && errno != EEXIST) return false;
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return true;
}

// Creates parent directories of `path` (no-op when there are none).
void ensureParents(const std::string &path) {
    std::string dir = dirNameOf(path);
    if (!dir.empty() && dir != "." && dir != "/") mkdirP(dir);
}

// ---------- whole-file text I/O ----------

std::string readWhole(const char *fn, const std::string &path) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) failIo(fn, "cannot read '" + path + "'");
    std::string out;
    char buf[16384];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, r);
    bool err = std::ferror(f) != 0;
    std::fclose(f);
    if (err) failIo(fn, "error while reading '" + path + "'");
    return out;
}

void writeWhole(const char *fn, const std::string &path, const char *mode,
                const char *data, size_t len) {
    ensureParents(path);
    FILE *f = std::fopen(path.c_str(), mode);
    if (!f) failIo(fn, "cannot open '" + path + "' for writing");
    if (len && std::fwrite(data, 1, len, f) != len) {
        std::fclose(f);
        failIo(fn, "error while writing '" + path + "'");
    }
    if (std::fclose(f) != 0) failIo(fn, "error while writing '" + path + "'");
}

PValue *bi_readFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "readFile");
    return rawi::makeStr(readWhole("readFile", path));
}

PValue *bi_writeFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    const char *d; size_t len;
    needStr(a, n, 0, path, "writeFile");
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "fs.writeFile: expects (path, data)");
    writeWhole("writeFile", path, "wb", d, len);
    return p_nil();
}

PValue *bi_appendFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    const char *d; size_t len;
    needStr(a, n, 0, path, "appendFile");
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "fs.appendFile: expects (path, data)");
    writeWhole("appendFile", path, "ab", d, len);
    return p_nil();
}

std::vector<std::string> splitLines(const std::string &content) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < content.size()) {
        size_t nl = content.find('\n', start);
        size_t end = nl == std::string::npos ? content.size() : nl;
        size_t e = end;
        if (e > start && content[e - 1] == '\r') e--;
        lines.push_back(content.substr(start, e - start));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return lines;
}

PValue *bi_readLines(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "readLines");
    std::vector<std::string> lines = splitLines(readWhole("readLines", path));
    PValue *list = p_list();
    for (auto &line : lines) p_list_add(list, rawi::makeStr(line));
    return list;
}

PValue *bi_writeLines(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "writeLines");
    PValue *lst = n > 1 ? deref(a[1]) : nullptr;
    int64_t len = rawi::listLen(lst);
    if (len < 0)
        rawi::fail(P_ERR_TYPE, "fs.writeLines: expects (path, lines list)");
    std::string out;
    for (int64_t i = 0; i < len; i++) {
        std::string line;
        if (!rawi::listStrArg(lst, i, line))
            rawi::fail(P_ERR_TYPE, "fs.writeLines: lines must be strings");
        out += line;
        out.push_back('\n');
    }
    writeWhole("writeLines", path, "wb", out.data(), out.size());
    return p_nil();
}

// ---------- queries ----------

PValue *bi_exists(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "exists");
    return p_bool(statPath(path).exists ? 1 : 0);
}

PValue *bi_isDir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "isDir");
    return p_bool(statPath(path).isDir ? 1 : 0);
}

PValue *bi_isFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "isFile");
    return p_bool(statPath(path).isFile ? 1 : 0);
}

PValue *bi_stat(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "stat");
    StatInfo si = statPath(path);
    if (!si.exists) failIo("stat", "cannot stat '" + path + "'");
    PValue *map = p_map();
    p_index_set_string(map, "size", p_int(si.size));
    p_index_set_string(map, "mtime", p_int(si.mtime));
    p_index_set_string(map, "isDir", p_bool(si.isDir ? 1 : 0));
    p_index_set_string(map, "isFile", p_bool(si.isFile ? 1 : 0));
    return map;
}

PValue *bi_size(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "size");
    StatInfo si = statPath(path);
    if (!si.exists) failIo("size", "cannot stat '" + path + "'");
    return p_int(si.size);
}

PValue *bi_list(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "list");
    std::vector<std::string> names;
#if RAW_WINDOWS
    std::string pattern = path;
    if (!pattern.empty() && pattern.back() != '\\' && pattern.back() != '/') pattern.push_back('\\');
    pattern += "*";
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) failIo("list", "cannot open directory '" + path + "'");
    do {
        std::string name = fd.cFileName;
        if (name != "." && name != "..") names.push_back(name);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(path.c_str());
    if (!d) failIo("list", "cannot open directory '" + path + "'");
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name != "." && name != "..") names.push_back(name);
    }
    closedir(d);
#endif
    std::sort(names.begin(), names.end());
    PValue *list = p_list();
    for (auto &name : names) p_list_add(list, rawi::makeStr(name));
    return list;
}

// ---------- directories & mutation ----------

PValue *bi_cwd(PEnv *, int64_t, PValue **) { return rawi::makeStr(getCwd()); }

PValue *bi_chdir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "chdir");
#if RAW_WINDOWS
    if (_chdir(path.c_str()) != 0) failIo("chdir", "cannot change directory to '" + path + "'");
#else
    if (chdir(path.c_str()) != 0) failIo("chdir", "cannot change directory to '" + path + "'");
#endif
    return p_nil();
}

PValue *bi_home(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    const char *v = std::getenv("USERPROFILE");
    if (v && *v) return p_string(v);
    const char *drive = std::getenv("HOMEDRIVE");
    const char *path = std::getenv("HOMEPATH");
    if (drive && path) return rawi::makeStr(std::string(drive) + path);
    return p_nil();
#else
    const char *v = std::getenv("HOME");
    return (v && *v) ? p_string(v) : p_nil();
#endif
}

PValue *bi_mkdir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "mkdir");
    StatInfo si = statPath(path);
    if (si.exists && si.isDir) return p_nil();
    if (si.exists) failMsg("mkdir", "'" + path + "' exists and is not a directory");
    if (!mkdirP(path)) failIo("mkdir", "cannot create directory '" + path + "'");
    return p_nil();
}

PValue *bi_removeFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "removeFile");
    StatInfo si = statPath(path);
    if (!si.exists) failIo("removeFile", "no such file '" + path + "'");
    if (si.isDir) failMsg("removeFile", "'" + path + "' is a directory (use removeDir)");
#if RAW_WINDOWS
    if (!DeleteFileA(path.c_str())) failIo("removeFile", "cannot remove '" + path + "'");
#else
    if (unlink(path.c_str()) != 0) failIo("removeFile", "cannot remove '" + path + "'");
#endif
    return p_nil();
}

PValue *bi_removeDir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "removeDir");
    StatInfo si = statPath(path);
    if (!si.exists) failIo("removeDir", "no such directory '" + path + "'");
    if (!si.isDir) failMsg("removeDir", "'" + path + "' is not a directory (use removeFile)");
#if RAW_WINDOWS
    if (!_rmdir(path.c_str())) failIo("removeDir", "cannot remove '" + path + "' (not empty?)");
#else
    if (rmdir(path.c_str()) != 0) failIo("removeDir", "cannot remove '" + path + "' (not empty?)");
#endif
    return p_nil();
}

PValue *bi_removeAll(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "removeAll");
    if (!statPath(path).exists) failIo("removeAll", "no such path '" + path + "'");
    std::error_code ec;
    fsys::remove_all(fsys::path(path), ec);
    if (ec) failMsg("removeAll", "cannot remove '" + path + "': " + ec.message());
    return p_nil();
}

PValue *bi_move(PEnv *, int64_t n, PValue **a) {
    std::string from, to;
    needStr(a, n, 0, from, "move");
    needStr(a, n, 1, to, "move");
    if (!statPath(from).exists) failIo("move", "no such path '" + from + "'");
    ensureParents(to);
    std::error_code ec;
    fsys::rename(fsys::path(from), fsys::path(to), ec);
    if (ec) { // e.g. EXDEV across devices: copy + remove
        fsys::copy(fsys::path(from), fsys::path(to),
                   fsys::copy_options::recursive | fsys::copy_options::overwrite_existing, ec);
        if (ec) failMsg("move", "cannot move '" + from + "' to '" + to + "': " + ec.message());
        fsys::remove_all(fsys::path(from), ec);
        if (ec) failMsg("move", "copied to '" + to + "' but could not remove '" + from + "': " + ec.message());
    }
    return p_nil();
}

PValue *bi_copy(PEnv *, int64_t n, PValue **a) {
    std::string from, to;
    needStr(a, n, 0, from, "copy");
    needStr(a, n, 1, to, "copy");
    if (!statPath(from).exists) failIo("copy", "no such path '" + from + "'");
    ensureParents(to);
    std::error_code ec;
    fsys::copy(fsys::path(from), fsys::path(to),
               fsys::copy_options::recursive | fsys::copy_options::overwrite_existing, ec);
    if (ec) failMsg("copy", "cannot copy '" + from + "' to '" + to + "': " + ec.message());
    return p_nil();
}

// ---------- temp paths ----------

std::string tempBase() {
#if RAW_WINDOWS
    char buf[1024];
    DWORD n = GetTempPathA(sizeof(buf), buf);
    if (n > 0 && n < sizeof(buf)) return buf;
    return ".";
#else
    const char *t = std::getenv("TMPDIR");
    return (t && *t) ? t : "/tmp";
#endif
}

PValue *bi_tempDir(PEnv *, int64_t, PValue **) {
    std::string base = tempBase();
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) base.pop_back();
#if RAW_WINDOWS
    for (int i = 0; i < 100; i++) {
        std::string path = base + "\\piskra-tmp-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(i);
        if (_mkdir(path.c_str()) == 0) return rawi::makeStr(path);
    }
    failIo("tempDir", "no unique directory available");
#else
    for (int i = 0; i < 100; i++) {
        std::string path = base + "/piskra-XXXXXX";
        std::vector<char> tmpl(path.begin(), path.end());
        tmpl.push_back('\0');
        if (mkdtemp(tmpl.data())) return p_string(tmpl.data());
        if (errno != EEXIST && errno != EINVAL) break;
    }
    failIo("tempDir", "mkdtemp failed");
#endif
}

PValue *bi_tempFile(PEnv *, int64_t, PValue **) {
    std::string base = tempBase();
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) base.pop_back();
#if RAW_WINDOWS
    char buf[1024];
    if (GetTempFileNameA(base.c_str(), "pkr", 0, buf) == 0)
        failIo("tempFile", "GetTempFileName failed");
    return p_string(buf);
#else
    std::string path = base + "/piskra-XXXXXX";
    std::vector<char> tmpl(path.begin(), path.end());
    tmpl.push_back('\0');
    int fd = mkstemp(tmpl.data());
    if (fd < 0) failIo("tempFile", "mkstemp failed");
    close(fd);
    return p_string(tmpl.data());
#endif
}

// ---------- path helpers ----------

PValue *bi_join(PEnv *, int64_t n, PValue **a) {
    std::string result;
    for (int64_t i = 0; i < n; i++) {
        std::string part;
        const char *d; size_t len;
        if (!rawi::strArg(a, n, i, &d, &len))
            rawi::fail(P_ERR_TYPE, "fs.join: expects path strings");
        part.assign(d, len);
        if (part.empty()) continue;
        if (isAbsolute(part)) result = part;
        else if (result.empty()) result = part;
        else {
            if (!isSep(result.back())) result.push_back('/');
            result += part;
        }
    }
    return rawi::makeStr(result);
}

PValue *bi_basename(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "basename");
    return rawi::makeStr(baseNameOf(path));
}

PValue *bi_dirname(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "dirname");
    return rawi::makeStr(dirNameOf(path));
}

PValue *bi_ext(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "ext");
    return rawi::makeStr(extOf(path));
}

PValue *bi_norm(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "norm");
    return rawi::makeStr(normPath(path));
}

PValue *bi_abs(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "abs");
    if (isAbsolute(path)) return rawi::makeStr(normPath(path));
    return rawi::makeStr(normPath(getCwd() + "/" + path));
}

// ---------- File objects (open) ----------

long long registerFile(FILE *f) {
    std::lock_guard<std::mutex> lock(g_mutex);
    long long h = g_nextHandle++;
    g_files[h] = f;
    return h;
}

long long envHandle(PEnv *env) {
    PValue *d = deref(p_env_get(env, "handle"));
    return (d && p_is_int(d)) ? p_as_int(d) : -1;
}

FILE *envFile(PEnv *env, const char *fn) {
    long long h = envHandle(env);
    if (h < 0) {
        rawi::fail(P_ERR_TYPE, (std::string("fs.") + fn + ": file is closed").c_str());
    }
    g_mutex.lock();
    auto it = g_files.find(h);
    FILE *f = it == g_files.end() ? nullptr : it->second;
    g_mutex.unlock();
    if (!f) rawi::fail(P_ERR_TYPE, (std::string("fs.") + fn + ": file is closed").c_str());
    return f;
}

PValue *bi_fRead(PEnv *env, int64_t n, PValue **a) {
    FILE *f = envFile(env, "read");
    long long count = -1;
    if (n > 0 && !rawi::intArg(a, n, 0, count))
        rawi::fail(P_ERR_TYPE, "fs.read: expects an optional byte count");
    if (count < 0) {
        std::string out;
        char buf[16384];
        size_t r;
        while ((r = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, r);
        return rawi::makeStr(out);
    }
    std::vector<char> buf((size_t)count);
    size_t got = count ? std::fread(buf.data(), 1, (size_t)count, f) : 0;
    return p_string_len(buf.data(), (int64_t)got);
}

PValue *bi_fReadAll(PEnv *env, int64_t, PValue **) {
    FILE *f = envFile(env, "readAll");
    std::string out;
    char buf[16384];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, r);
    return rawi::makeStr(out);
}

PValue *bi_fReadLine(PEnv *env, int64_t, PValue **) {
    FILE *f = envFile(env, "readLine");
    std::string out;
    int c;
    bool nl = false;
    while ((c = std::fgetc(f)) != EOF) {
        if (c == '\n') { nl = true; break; }
        out.push_back((char)c);
    }
    if (nl && !out.empty() && out.back() == '\r') out.pop_back();
    return rawi::makeStr(out);
}

PValue *bi_fWrite(PEnv *env, int64_t n, PValue **a) {
    FILE *f = envFile(env, "write");
    const char *d; size_t len;
    if (!rawi::strArg(a, n, 0, &d, &len))
        rawi::fail(P_ERR_TYPE, "fs.write: expects a string");
    size_t w = len ? std::fwrite(d, 1, len, f) : 0;
    if (w < len) failIo("write", "short write");
    return p_int((long long)w);
}

PValue *bi_fSeek(PEnv *env, int64_t n, PValue **a) {
    FILE *f = envFile(env, "seek");
    long long off, whence = SEEK_SET;
    if (!rawi::intArg(a, n, 0, off))
        rawi::fail(P_ERR_TYPE, "fs.seek: expects (offset[, whence])");
    if (n > 1 && !rawi::intArg(a, n, 1, whence))
        rawi::fail(P_ERR_TYPE, "fs.seek: expects (offset[, whence])");
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
        rawi::fail(P_ERR_TYPE, "fs.seek: whence must be SEEK_SET/SEEK_CUR/SEEK_END");
#if RAW_WINDOWS
    int r = _fseeki64(f, off, (int)whence);
#else
    int r = fseeko(f, (off_t)off, (int)whence);
#endif
    if (r != 0) failIo("seek", "seek failed");
    return p_nil();
}

PValue *bi_fTell(PEnv *env, int64_t, PValue **) {
    FILE *f = envFile(env, "tell");
#if RAW_WINDOWS
    __int64 pos = _ftelli64(f);
#else
    off_t pos = ftello(f);
#endif
    if (pos < 0) failIo("tell", "tell failed");
    return p_int((long long)pos);
}

PValue *bi_fEof(PEnv *env, int64_t, PValue **) {
    return p_bool(std::feof(envFile(env, "eof")) ? 1 : 0);
}

PValue *bi_fFlush(PEnv *env, int64_t, PValue **) {
    if (std::fflush(envFile(env, "flush")) != 0) failIo("flush", "flush failed");
    return p_nil();
}

PValue *bi_fClose(PEnv *env, int64_t, PValue **) {
    long long h = envHandle(env);
    if (h < 0)
        rawi::fail(P_ERR_TYPE, "fs.close: file is already closed");
    FILE *f = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_files.find(h);
        if (it != g_files.end()) { f = it->second; g_files.erase(it); }
    }
    if (f) std::fclose(f);
    p_env_define(env, "handle", p_int(-1));
    PValue *fileMap = deref(p_env_get(env, "file"));
    if (fileMap && tagof(fileMap) == V_MAP)
        p_index_set_string(fileMap, "closed", p_bool(1));
    return p_nil();
}

PValue *bi_fileString(PEnv *env, int64_t, PValue **) {
    PValue *d = deref(p_env_get(env, "path"));
    std::string path = (d && tagof(d) == V_STRING)
                             ? std::string(d->as.string.data, (size_t)d->as.string.len)
                             : "?";
    std::string out = "<file \"" + path + "\"";
    if (envHandle(env) < 0) out += " (closed)";
    out.push_back('>');
    return rawi::makeStr(out);
}

PValue *bi_open(PEnv *env, int64_t n, PValue **a) {
    std::string path, mode = "r";
    needStr(a, n, 0, path, "open");
    if (n > 1) needStr(a, n, 1, mode, "open");
    if (mode.empty() || (mode[0] != 'r' && mode[0] != 'w' && mode[0] != 'a'))
        rawi::fail(P_ERR_TYPE, "fs.open: mode must start with 'r', 'w', or 'a'");
    if (mode[0] != 'r') ensureParents(path);
    FILE *f = std::fopen(path.c_str(), mode.c_str());
    if (!f) failIo("open", "cannot open '" + path + "'");
    long long h = registerFile(f);

    PValue *file = p_map();
    p_index_set_string(file, "path", rawi::makeStr(path));
    p_index_set_string(file, "closed", p_bool(0));

    PEnv *cap = p_env_new(env);
    p_env_define(cap, "handle", p_int(h));
    p_env_define(cap, "path", rawi::makeStr(path));
    p_env_define(cap, "file", file);

    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(file, name, p_function(fn, cap, "", params, 0, 0));
    };
    def("read", bi_fRead, 1);
    def("readAll", bi_fReadAll, 0);
    def("readLine", bi_fReadLine, 0);
    def("write", bi_fWrite, 1);
    def("seek", bi_fSeek, 2);
    def("tell", bi_fTell, 0);
    def("eof", bi_fEof, 0);
    def("flush", bi_fFlush, 0);
    def("close", bi_fClose, 0);
    p_meta_define(file, P_META_STRING, p_function(bi_fileString, cap, "", 1, 0, 0));
    return file;
}

// ---------- JSON ----------

struct JsonParser {
    const char *p;
    const char *end;
    int depth = 0;

    [[noreturn]] void failHere(const char *base, const char *what) {
        char msg[256];
        std::snprintf(msg, sizeof msg, "fs.readJson: invalid JSON at offset %lld: %s",
                      (long long)(p - base), what);
        rawi::fail(P_ERR_TYPE, msg);
    }
    void skipWs() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    }
    bool consume(char c) {
        if (p < end && *p == c) { p++; return true; }
        return false;
    }
    static void appendUtf8(std::string &out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back((char)cp);
        } else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    bool hex4(uint32_t &out) {
        if (end - p < 4) return false;
        out = 0;
        for (int i = 0; i < 4; i++) {
            char c = p[i];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') out |= (uint32_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= (uint32_t)(c - 'A' + 10);
            else return false;
        }
        p += 4;
        return true;
    }
    std::string parseStringRaw(const char *base) {
        // p points at opening quote
        p++;
        std::string out;
        for (;;) {
            if (p >= end) failHere(base, "unterminated string");
            unsigned char c = (unsigned char)*p;
            if (c == '"') { p++; return out; }
            if (c == '\\') {
                p++;
                if (p >= end) failHere(base, "unterminated escape");
                char e = *p++;
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp;
                        if (!hex4(cp)) failHere(base, "bad \\u escape");
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // possible surrogate pair
                            if (end - p >= 2 && p[0] == '\\' && p[1] == 'u') {
                                const char *save = p;
                                p += 2;
                                uint32_t lo;
                                if (hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                } else {
                                    p = save;
                                    cp = 0xFFFD;
                                }
                            } else {
                                cp = 0xFFFD;
                            }
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            cp = 0xFFFD;
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default: failHere(base, "unknown escape");
                }
                continue;
            }
            if (c < 0x20) failHere(base, "control character in string");
            out.push_back((char)c);
            p++;
        }
    }
    PValue *parseValue(const char *base) {
        if (++depth > 512) failHere(base, "nesting too deep");
        skipWs();
        PValue *v = nullptr;
        if (p >= end) failHere(base, "unexpected end of input");
        char c = *p;
        if (c == '{') {
            p++;
            v = p_map();
            skipWs();
            if (!consume('}')) {
                for (;;) {
                    skipWs();
                    if (p >= end || *p != '"') failHere(base, "expected an object key string");
                    std::string key = parseStringRaw(base);
                    skipWs();
                    if (!consume(':')) failHere(base, "expected ':' after object key");
                    PValue *val = parseValue(base);
                    p_index_set_string(v, key.c_str(), val);
                    skipWs();
                    if (consume(',')) continue;
                    if (consume('}')) break;
                    failHere(base, "expected ',' or '}' in object");
                }
            }
        } else if (c == '[') {
            p++;
            v = p_list();
            skipWs();
            if (!consume(']')) {
                for (;;) {
                    PValue *el = parseValue(base);
                    p_list_add(v, el);
                    skipWs();
                    if (consume(',')) continue;
                    if (consume(']')) break;
                    failHere(base, "expected ',' or ']' in array");
                }
            }
        } else if (c == '"') {
            std::string s = parseStringRaw(base);
            v = p_string_len(s.data(), (int64_t)s.size());
        } else if (c == 't') {
            if (end - p >= 4 && std::memcmp(p, "true", 4) == 0) { p += 4; v = p_bool(1); }
            else failHere(base, "invalid literal");
        } else if (c == 'f') {
            if (end - p >= 5 && std::memcmp(p, "false", 5) == 0) { p += 5; v = p_bool(0); }
            else failHere(base, "invalid literal");
        } else if (c == 'n') {
            if (end - p >= 4 && std::memcmp(p, "null", 4) == 0) { p += 4; v = p_nil(); }
            else failHere(base, "invalid literal");
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            const char *start = p;
            bool isFloat = false;
            if (p < end && *p == '-') p++;
            while (p < end && *p >= '0' && *p <= '9') p++;
            if (p < end && *p == '.') {
                isFloat = true;
                p++;
                while (p < end && *p >= '0' && *p <= '9') p++;
            }
            if (p < end && (*p == 'e' || *p == 'E')) {
                isFloat = true;
                p++;
                if (p < end && (*p == '+' || *p == '-')) p++;
                while (p < end && *p >= '0' && *p <= '9') p++;
            }
            std::string tok(start, (size_t)(p - start));
            if (!isFloat) {
                errno = 0;
                char *ep = nullptr;
                long long iv = std::strtoll(tok.c_str(), &ep, 10);
                if (ep && *ep == 0 && errno != ERANGE) { v = p_int(iv); depth--; return v; }
            }
            char *ep = nullptr;
            double dv = std::strtod(tok.c_str(), &ep);
            if (!ep || *ep != 0) failHere(base, "invalid number");
            v = p_float(dv);
        } else {
            failHere(base, "unexpected character");
        }
        depth--;
        return v;
    }
};

PValue *bi_readJson(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "readJson");
    std::string content = readWhole("readJson", path);
    JsonParser jp;
    jp.p = content.data();
    jp.end = content.data() + content.size();
    PValue *v = jp.parseValue(content.data());
    jp.skipWs();
    if (jp.p != jp.end)
        rawi::fail(P_ERR_TYPE, "fs.readJson: trailing characters after JSON value");
    return v;
}

void jsonEscape(const std::string &s, std::string &out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    out.push_back('"');
}

std::string formatDouble(double d) {
    if (!std::isfinite(d)) return "null";
    char buf[40];
    std::snprintf(buf, sizeof buf, "%.17g", d);
    std::string s = buf;
    if (s.find_first_of(".eE") != std::string::npos && s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

bool jsonWrite(PValue *value, std::string &out, bool pretty, int depth) {
    if (depth > 512) return false;
    PValue *v = deref(value);
    if (!v) { out += "null"; return true; }
    switch (tagof(v)) {
        case V_NIL: out += "null"; return true;
        case V_BOOL: out += v->as.boolean ? "true" : "false"; return true;
        case V_INT: {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%lld", p_as_int(v));
            out += buf;
            return true;
        }
        case V_FLOAT: out += formatDouble(v->as.real); return true;
        case V_STRING: jsonEscape(std::string(v->as.string.data, (size_t)v->as.string.len), out); return true;
        case V_LIST: {
            size_t len = v->as.list.len;
            if (len == 0) { out += "[]"; return true; }
            out.push_back('[');
            for (size_t i = 0; i < len; i++) {
                if (i) out.push_back(',');
                if (pretty) { out.push_back('\n'); out.append((size_t)(depth + 1) * 2, ' '); }
                if (v->as.list.storageKind==P_LIST_INT) {
                    char num[32];
                    std::snprintf(num, sizeof num, "%lld", v->as.list.intItems[i]);
                    out += num;
                } else if(v->as.list.storageKind==P_LIST_BOOL) {
                    out += ((int8_t*)v->as.list.intItems)[i] ? "true" : "false";
                } else if(v->as.list.storageKind==P_LIST_FLOAT) {
                    out += formatDouble(((double*)v->as.list.intItems)[i]);
                } else if (!jsonWrite(v->as.list.items[i], out, pretty, depth + 1)) {
                    return false;
                }
            }
            if (pretty) { out.push_back('\n'); out.append((size_t)depth * 2, ' '); }
            out.push_back(']');
            return true;
        }
        case V_MAP: {
            std::vector<std::pair<std::string, PValue *>> entries;
            for (Entry *e = v->as.map.first; e; e = e->next) {
                PValue *k = deref(e->keyValue);
                std::string key;
                if (!k) return false;
                if (tagof(k) == V_STRING) key.assign(k->as.string.data, (size_t)k->as.string.len);
                else if (p_is_int(k)) { char buf[32]; std::snprintf(buf, sizeof buf, "%lld", p_as_int(k)); key = buf; }
                else if (tagof(k) == V_FLOAT) key = formatDouble(k->as.real);
                else if (tagof(k) == V_BOOL) key = k->as.boolean ? "true" : "false";
                else if (tagof(k) == V_NIL) key = "null";
                else return false;
                entries.push_back({key, e->value});
            }
            if (entries.empty()) { out += "{}"; return true; }
            out.push_back('{');
            for (size_t i = 0; i < entries.size(); i++) {
                if (i) out.push_back(',');
                if (pretty) { out.push_back('\n'); out.append((size_t)(depth + 1) * 2, ' '); }
                jsonEscape(entries[i].first, out);
                out += pretty ? ": " : ":";
                if (!jsonWrite(entries[i].second, out, pretty, depth + 1)) return false;
            }
            if (pretty) { out.push_back('\n'); out.append((size_t)depth * 2, ' '); }
            out.push_back('}');
            return true;
        }
        default: return false;
    }
}

PValue *bi_writeJson(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "writeJson");
    if (n < 2)
        rawi::fail(P_ERR_TYPE, "fs.writeJson: expects (path, value[, pretty])");
    bool pretty = false;
    if (n > 2) {
        PValue *v = deref(a[2]);
        pretty = v && ((tagof(v) == V_BOOL && v->as.boolean) || (p_is_int(v) && p_as_int(v) != 0));
    }
    std::string out;
    if (!jsonWrite(a[1], out, pretty, 0))
        rawi::fail(P_ERR_TYPE, "fs.writeJson: value cannot be represented as JSON (unsupported type or too deep/cyclic)");
    writeWhole("writeJson", path, "wb", out.data(), out.size());
    return p_nil();
}

PValue *fs_init(PEnv *env, int64_t, PValue **) {
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_env_define(env, name, p_function(fn, env, "", params, 0, 0));
    };
    def("readFile", bi_readFile, 1);
    def("writeFile", bi_writeFile, 2);
    def("appendFile", bi_appendFile, 2);
    def("readLines", bi_readLines, 1);
    def("writeLines", bi_writeLines, 2);
    def("readJson", bi_readJson, 1);
    def("writeJson", bi_writeJson, 3);
    def("open", bi_open, 2);
    def("exists", bi_exists, 1);
    def("isDir", bi_isDir, 1);
    def("isFile", bi_isFile, 1);
    def("stat", bi_stat, 1);
    def("size", bi_size, 1);
    def("list", bi_list, 1);
    def("cwd", bi_cwd, 0);
    def("chdir", bi_chdir, 1);
    def("home", bi_home, 0);
    def("mkdir", bi_mkdir, 1);
    def("removeFile", bi_removeFile, 1);
    def("removeDir", bi_removeDir, 1);
    def("removeAll", bi_removeAll, 1);
    def("move", bi_move, 2);
    def("rename", bi_move, 2);
    def("copy", bi_copy, 2);
    def("tempDir", bi_tempDir, 0);
    def("tempFile", bi_tempFile, 0);
    def("join", bi_join, -1);
    def("basename", bi_basename, 1);
    def("dirname", bi_dirname, 1);
    def("ext", bi_ext, 1);
    def("norm", bi_norm, 1);
    def("abs", bi_abs, 1);
    p_env_define(env, "SEEK_SET", p_int(0));
    p_env_define(env, "SEEK_CUR", p_int(1));
    p_env_define(env, "SEEK_END", p_int(2));
    return p_nil();
}

} // namespace

extern "C" void piskra_register_fs_builtin(void) {
    p_module_register("fs", "fs", fs_init,
                      "readFile,writeFile,appendFile,readLines,writeLines,readJson,writeJson,"
                      "open,exists,isDir,isFile,stat,size,list,cwd,chdir,home,mkdir,"
                      "removeFile,removeDir,removeAll,move,rename,copy,tempDir,tempFile,"
                      "join,basename,dirname,ext,norm,abs,SEEK_SET,SEEK_CUR,SEEK_END", 1);
}
