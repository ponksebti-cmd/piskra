// raw.fs — files, directories, and paths.
// FILE* handles are opaque integers validated against a registry (same
// discipline as raw.memory blocks): use-after-close raises, never crashes.
// Errors are catchable P_ERR_IO with the OS message appended.

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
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

std::mutex g_mutex;
std::unordered_map<long long, FILE *> g_files;
long long g_nextHandle = 1;

void needStr(PValue **a, int64_t n, int64_t i, std::string &out, const char *msg) {
    const char *d; size_t len;
    if (!rawi::strArg(a, n, i, &d, &len)) rawi::fail(P_ERR_TYPE, msg);
    out.assign(d, len);
}

[[noreturn]] void failInvalid(const char *fn, long long h) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "raw.fs.%s: invalid file handle %lld", fn, h);
    rawi::fail(P_ERR_TYPE, msg);
}

[[noreturn]] void failIo(const char *fn, const std::string &what) {
    std::string msg = std::string("raw.fs.") + fn + ": " + what + ": " + std::strerror(errno);
    rawi::fail(P_ERR_IO, msg.c_str());
}

FILE *findFile(long long h, const char *fn) {
    g_mutex.lock();
    auto it = g_files.find(h);
    FILE *f = it == g_files.end() ? nullptr : it->second;
    g_mutex.unlock();
    if (!f) failInvalid(fn, h);
    return f;
}

FILE *fileArg(PValue **a, int64_t n, int64_t i, const char *fn) {
    long long h;
    if (!rawi::intArg(a, n, i, h)) {
        std::string msg = std::string("raw.fs.") + fn + ": expects a file handle";
        rawi::fail(P_ERR_TYPE, msg.c_str());
    }
    return findFile(h, fn);
}

long long registerFile(FILE *f) {
    std::lock_guard<std::mutex> lock(g_mutex);
    long long h = g_nextHandle++;
    g_files[h] = f;
    return h;
}

// ---- file I/O ----

PValue *bi_open(PEnv *, int64_t n, PValue **a) {
    std::string path, mode;
    needStr(a, n, 0, path, "raw.fs.open: expects (path, mode)");
    needStr(a, n, 1, mode, "raw.fs.open: expects (path, mode)");
    if (mode.empty() || (mode[0] != 'r' && mode[0] != 'w' && mode[0] != 'a'))
        rawi::fail(P_ERR_TYPE, "raw.fs.open: mode must start with 'r', 'w', or 'a'");
    FILE *f = std::fopen(path.c_str(), mode.c_str());
    if (!f) failIo("open", "cannot open '" + path + "'");
    return p_int(registerFile(f));
}

PValue *bi_close(PEnv *, int64_t n, PValue **a) {
    long long h;
    if (!rawi::intArg(a, n, 0, h))
        rawi::fail(P_ERR_TYPE, "raw.fs.close: expects a file handle");
    g_mutex.lock();
    auto it = g_files.find(h);
    if (it == g_files.end()) {
        g_mutex.unlock();
        failInvalid("close", h);
    }
    FILE *f = it->second;
    g_files.erase(it);
    g_mutex.unlock();
    std::fclose(f);
    return p_nil();
}

PValue *bi_read(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "read");
    long long count;
    if (!rawi::intArg(a, n, 1, count) || count < 0)
        rawi::fail(P_ERR_TYPE, "raw.fs.read: expects (handle, byte count)");
    std::vector<char> buf((size_t)count);
    size_t got = count ? std::fread(buf.data(), 1, (size_t)count, f) : 0;
    return p_string_len(buf.data(), (int64_t)got);
}

PValue *bi_readAll(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "readAll");
    std::string out;
    char buf[8192];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, r);
    return rawi::makeStr(out);
}

PValue *bi_readLine(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "readLine");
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

PValue *bi_write(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "write");
    const char *d; size_t len;
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.fs.write: expects (handle, string)");
    size_t w = len ? std::fwrite(d, 1, len, f) : 0;
    if (w < len && len > 0) failIo("write", "short write");
    return p_int((long long)w);
}

PValue *bi_tellImpl(FILE *f);

PValue *bi_seek(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "seek");
    long long off, whence;
    if (!rawi::intArg(a, n, 1, off) || !rawi::intArg(a, n, 2, whence) ||
        (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END))
        rawi::fail(P_ERR_TYPE, "raw.fs.seek: expects (handle, offset, SEEK_SET|SEEK_CUR|SEEK_END)");
#if RAW_WINDOWS
    int r = _fseeki64(f, off, (int)whence);
#else
    int r = fseeko(f, (off_t)off, (int)whence);
#endif
    if (r != 0) failIo("seek", "seek failed");
    return bi_tellImpl(f);
}

PValue *bi_tell(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "tell");
    return bi_tellImpl(f);
}

PValue *bi_tellImpl(FILE *f) {
#if RAW_WINDOWS
    __int64 pos = _ftelli64(f);
#else
    off_t pos = ftello(f);
#endif
    if (pos < 0) failIo("tell", "tell failed");
    return p_int((long long)pos);
}

PValue *bi_flush(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "flush");
    if (std::fflush(f) != 0) failIo("flush", "flush failed");
    return p_nil();
}

PValue *bi_eof(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "eof");
    return p_bool(std::feof(f) ? 1 : 0);
}

PValue *bi_fileno(PEnv *, int64_t n, PValue **a) {
    FILE *f = fileArg(a, n, 0, "fileno");
#if RAW_WINDOWS
    return p_int((long long)_fileno(f));
#else
    return p_int((long long)fileno(f));
#endif
}

// Whole-file helpers.

std::string readWholeFile(const char *fn, const std::string &path) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) failIo(fn, "cannot open '" + path + "'");
    std::string out;
    char buf[8192];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, r);
    bool err = std::ferror(f) != 0;
    std::fclose(f);
    if (err) failIo(fn, "error reading '" + path + "'");
    return out;
}

void writeWholeFile(const char *fn, const std::string &path, const char *mode,
                    const char *data, size_t len) {
    FILE *f = std::fopen(path.c_str(), mode);
    if (!f) failIo(fn, "cannot open '" + path + "'");
    if (len && std::fwrite(data, 1, len, f) != len) {
        std::fclose(f);
        failIo(fn, "short write to '" + path + "'");
    }
    if (std::fclose(f) != 0) failIo(fn, "error writing '" + path + "'");
}

PValue *bi_readFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.readFile: expects a path");
    return rawi::makeStr(readWholeFile("readFile", path));
}

PValue *bi_writeFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    const char *d; size_t len;
    needStr(a, n, 0, path, "raw.fs.writeFile: expects (path, data)");
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.fs.writeFile: expects (path, data)");
    writeWholeFile("writeFile", path, "wb", d, len);
    return p_nil();
}

PValue *bi_appendFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    const char *d; size_t len;
    needStr(a, n, 0, path, "raw.fs.appendFile: expects (path, data)");
    if (!rawi::strArg(a, n, 1, &d, &len))
        rawi::fail(P_ERR_TYPE, "raw.fs.appendFile: expects (path, data)");
    writeWholeFile("appendFile", path, "ab", d, len);
    return p_nil();
}

// ---- directories ----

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

PValue *bi_cwd(PEnv *, int64_t, PValue **) { return rawi::makeStr(getCwd()); }

PValue *bi_chdir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.chdir: expects a path");
#if RAW_WINDOWS
    return p_bool(_chdir(path.c_str()) == 0 ? 1 : 0);
#else
    return p_bool(chdir(path.c_str()) == 0 ? 1 : 0);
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
            if (!mkdirOne(cur)) {
                // Already-existing directory is fine.
#if RAW_WINDOWS
                if (errno != EEXIST) return false;
#else
                if (errno != EEXIST) return false;
#endif
            }
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return true;
}

PValue *bi_mkdir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.mkdir: expects (path[, recursive])");
    bool recursive = false;
    if (n > 1) {
        PValue *v = deref(a[1]);
        recursive = v && tagof(v) == V_BOOL && v->as.boolean;
        if (!recursive && v && p_is_int(v)) recursive = p_as_int(v) != 0;
    }
    if (recursive) return p_bool(mkdirP(path) ? 1 : 0);
    return p_bool(mkdirOne(path) ? 1 : 0);
}

PValue *bi_rmdir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.rmdir: expects a path");
#if RAW_WINDOWS
    return p_bool(_rmdir(path.c_str()) == 0 ? 1 : 0);
#else
    return p_bool(rmdir(path.c_str()) == 0 ? 1 : 0);
#endif
}

PValue *bi_remove(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.remove: expects a path");
#if RAW_WINDOWS
    if (DeleteFileA(path.c_str())) return p_bool(1);
    return p_bool(RemoveDirectoryA(path.c_str()) ? 1 : 0);
#else
    if (unlink(path.c_str()) == 0) return p_bool(1);
    return p_bool(rmdir(path.c_str()) == 0 ? 1 : 0);
#endif
}

PValue *bi_rename(PEnv *, int64_t n, PValue **a) {
    std::string from, to;
    needStr(a, n, 0, from, "raw.fs.rename: expects (from, to)");
    needStr(a, n, 1, to, "raw.fs.rename: expects (from, to)");
    return p_bool(std::rename(from.c_str(), to.c_str()) == 0 ? 1 : 0);
}

PValue *bi_list(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.list: expects a directory path");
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

// ---- stat ----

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

PValue *bi_exists(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.exists: expects a path");
    return p_bool(statPath(path).exists ? 1 : 0);
}

PValue *bi_isDir(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.isDir: expects a path");
    return p_bool(statPath(path).isDir ? 1 : 0);
}

PValue *bi_isFile(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.isFile: expects a path");
    return p_bool(statPath(path).isFile ? 1 : 0);
}

PValue *bi_stat(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.stat: expects a path");
    StatInfo si = statPath(path);
    if (!si.exists) failIo("stat", "cannot stat '" + path + "'");
    PValue *map = p_map();
    p_index_set_string(map, "size", p_int(si.size));
    p_index_set_string(map, "mtime", p_int(si.mtime));
    p_index_set_string(map, "isDir", p_bool(si.isDir ? 1 : 0));
    p_index_set_string(map, "isFile", p_bool(si.isFile ? 1 : 0));
    return map;
}

// ---- temp paths ----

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
    rawi::fail(P_ERR_IO, "raw.fs.tempDir: no unique directory available");
#else
    for (int i = 0; i < 100; i++) {
        std::string path = base + "/piskra-XXXXXX";
        std::vector<char> tmpl(path.begin(), path.end());
        tmpl.push_back('\0');
        if (mkdtemp(tmpl.data())) return p_string(tmpl.data());
        // mkdtemp rewrites the template; rebuild each attempt (already rebuilt).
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
    UINT r = GetTempFileNameA(base.c_str(), "pkr", 0, buf);
    if (r == 0) rawi::fail(P_ERR_IO, "raw.fs.tempFile: GetTempFileName failed");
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

// ---- path manipulation (lexical, '/' separators; '\\' too on Windows) ----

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
            // skip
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
    if (abs && out.size() == 1) return out;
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
    // i is just past the separator before the basename (or 0)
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

PValue *bi_join(PEnv *, int64_t n, PValue **a) {
    std::string result;
    for (int64_t i = 0; i < n; i++) {
        std::string part;
        const char *d; size_t len;
        if (!rawi::strArg(a, n, i, &d, &len))
            rawi::fail(P_ERR_TYPE, "raw.fs.join: expects path strings");
        part.assign(d, len);
        if (part.empty()) continue;
        if (isAbsolute(part)) {
            result = part;
        } else if (result.empty()) {
            result = part;
        } else {
            if (!isSep(result.back())) result.push_back('/');
            result += part;
        }
    }
    return rawi::makeStr(result);
}

PValue *bi_basename(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.basename: expects a path");
    return rawi::makeStr(baseNameOf(path));
}

PValue *bi_dirname(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.dirname: expects a path");
    return rawi::makeStr(dirNameOf(path));
}

PValue *bi_ext(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.ext: expects a path");
    return rawi::makeStr(extOf(path));
}

PValue *bi_norm(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.norm: expects a path");
    return rawi::makeStr(normPath(path));
}

PValue *bi_abs(PEnv *, int64_t n, PValue **a) {
    std::string path;
    needStr(a, n, 0, path, "raw.fs.abs: expects a path");
    if (isAbsolute(path)) return rawi::makeStr(normPath(path));
    return rawi::makeStr(normPath(getCwd() + "/" + path));
}

} // namespace

void raw_fs_define(PEnv *env) {
    PValue *fs = p_map();
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(fs, name, p_function(fn, env, "", params, 0, 0));
    };
    def("open", bi_open, 2);
    def("close", bi_close, 1);
    def("read", bi_read, 2);
    def("readAll", bi_readAll, 1);
    def("readLine", bi_readLine, 1);
    def("write", bi_write, 2);
    def("seek", bi_seek, 3);
    def("tell", bi_tell, 1);
    def("flush", bi_flush, 1);
    def("eof", bi_eof, 1);
    def("fileno", bi_fileno, 1);
    def("readFile", bi_readFile, 1);
    def("writeFile", bi_writeFile, 2);
    def("appendFile", bi_appendFile, 2);
    def("cwd", bi_cwd, 0);
    def("chdir", bi_chdir, 1);
    def("list", bi_list, 1);
    def("mkdir", bi_mkdir, 2);
    def("rmdir", bi_rmdir, 1);
    def("remove", bi_remove, 1);
    def("rename", bi_rename, 2);
    def("exists", bi_exists, 1);
    def("isDir", bi_isDir, 1);
    def("isFile", bi_isFile, 1);
    def("stat", bi_stat, 1);
    def("tempDir", bi_tempDir, 0);
    def("tempFile", bi_tempFile, 0);
    def("join", bi_join, -1);
    def("basename", bi_basename, 1);
    def("dirname", bi_dirname, 1);
    def("ext", bi_ext, 1);
    def("norm", bi_norm, 1);
    def("abs", bi_abs, 1);
    p_index_set_string(fs, "SEEK_SET", p_int(0));
    p_index_set_string(fs, "SEEK_CUR", p_int(1));
    p_index_set_string(fs, "SEEK_END", p_int(2));
    p_env_define(env, "fs", fs);
}
