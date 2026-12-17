// regex: a feature-rich regular-expression module built on C++ <regex>.
//
// Design goals: easy to use, feature rich, and reasonably optimized.
//   * A compile cache so repeated use of the same pattern is cheap.
//   * Named capture groups `(?<name>...)` / `(?P<name>...)` (re-written to
//     plain numbered groups before handing to std::regex, with a name->index
//     map so the Piskra API can expose them).
//   * Pattern handles: `regex.compile(pattern, flags)` returns a reusable
//     handle usable anywhere a pattern string is accepted.
//   * `flags`: i (case-insensitive), m (multiline anchors), s (dotall),
//     x (ignore unescaped whitespace and # comments), g (global operations,
//     which is also the default for findall/finditer/replace).
//
// Pattern arguments may be a string or a compiled handle (map with a
// "pattern" string key).
#include "piskra_dynamic.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using std::string;

// Borrowed view of a Piskra string argument.
bool strArg(PValue **a, int64_t n, int64_t i, string &out) {
    if (i >= n) return false;
    PValue *v = p_deref(a[i]);
    if (!v || tagof(v) != V_STRING) return false;
    out.assign(v->as.string.data, (size_t)v->as.string.len);
    return true;
}

inline PValue *strOut(const string &s) {
    return p_string_len(s.data(), (int64_t)s.size());
}

bool isMapWithPattern(PValue *v, string &pattern, string &flags) {
    v = p_deref(v);
    if (!v || tagof(v) != V_MAP) return false;
    PValue *p = p_map_get_string_unlocked(v, "pattern");
    p = p_deref(p);
    if (!p || tagof(p) != V_STRING) return false;
    pattern.assign(p->as.string.data, (size_t)p->as.string.len);
    flags.clear();
    PValue *fl = p_deref(p_map_get_string_unlocked(v, "flags"));
    if (fl && tagof(fl) == V_STRING)
        flags.assign(fl->as.string.data, (size_t)fl->as.string.len);
    return true;
}

// Resolve a pattern argument (string or handle) into pattern+flags text.
bool resolvePattern(PValue **a, int64_t n, int64_t i, string &pattern, string &flags) {
    PValue *v = (i < n) ? p_deref(a[i]) : nullptr;
    flags.clear();
    if (isMapWithPattern(v, pattern, flags)) return true;
    return strArg(a, n, i, pattern);
}

// Re-write (?<name>...) / (?P<name>...) into plain capturing groups and build
// the name->1-based-index map. Returns false (and leaves pattern unchanged) if
// no named groups were found, so the common path avoids surprises.
bool rewriteNamedGroups(const string &in, string &out, std::map<string, int> &named) {
    if (in.find("(?<") == string::npos && in.find("(?P<") == string::npos)
        return false;
    out.clear();
    named.clear();
    bool inClass = false;
    int cap = 0;
    size_t len = in.size();
    for (size_t i = 0; i < len; i++) {
        char c = in[i];
        if (inClass) {
            out += c;
            if (c == '\\' && i + 1 < len) { out += in[i + 1]; i++; continue; }
            if (c == ']') inClass = false;
            continue;
        }
        if (c == '\\') { out += c; if (i + 1 < len) { out += in[i + 1]; i++; } continue; }
        if (c == '[') { inClass = true; out += c; continue; }
        if (c == '(') {
            if (i + 1 < len && in[i + 1] == '?') {
                bool namedGroup = false;
                if (i + 3 < len && in[i + 2] == '<' && in[i + 3] != '=' && in[i + 3] != '!') {
                    namedGroup = true; // (?<name>
                } else if (i + 3 < len && in[i + 2] == 'P' && in[i + 3] == '<') {
                    namedGroup = true; // (?P<name>
                }
                if (namedGroup) {
                    size_t j = (in[i + 2] == 'P') ? i + 4 : i + 3;
                    size_t end = j;
                    while (end < len && in[end] != '>') end++;
                    string name = in.substr(j, end - j);
                    cap++;
                    if (!name.empty()) named[name] = cap;
                    out += '(';           // becomes a plain capturing group
                    i = (end < len) ? end : len - 1; // skip to after '>'
                    continue;
                }
                // (?: (?= (?! (?<= (?<!  -> non-capturing, copy verbatim
                out += '(';
                continue;
            }
            cap++;
            out += '(';
            continue;
        }
        out += c;
    }
    return !named.empty();
}

bool validFlags(const string &f) {
    for (char c : f) if (c != 'i' && c != 'm' && c != 's' && c != 'x' && c != 'g') return false;
    return true;
}

std::regex::flag_type parseFlags(const string &f) {
    std::regex::flag_type fl = std::regex::ECMAScript | std::regex::optimize;
    if (f.find('i') != string::npos) fl |= std::regex::icase;
    if (f.find('m') != string::npos) fl |= std::regex::multiline;
    return fl;
}

string rewriteFlags(const string &pattern, const string &flags) {
    bool dotall = flags.find('s') != string::npos, extended = flags.find('x') != string::npos;
    if (!dotall && !extended) return pattern;
    string out; bool inClass = false, comment = false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        char c = pattern[i];
        if (comment) { if (c == '\n') comment = false; continue; }
        if (c == '\\') { out += c; if (i + 1 < pattern.size()) out += pattern[++i]; continue; }
        if (inClass) { out += c; if (c == ']') inClass = false; continue; }
        if (extended && c == '#') { comment = true; continue; }
        if (extended && std::isspace((unsigned char)c)) continue;
        if (c == '[') { inClass = true; out += c; continue; }
        if (dotall && c == '.') out += "[\\s\\S]";
        else out += c;
    }
    return out;
}

struct Compiled { std::regex re; std::map<string, int> named; bool hasNamed; };

std::mutex g_cacheMutex;
std::unordered_map<string, Compiled> g_cache;

const Compiled *getCompiled(const string &pattern, const string &flags, string &err) {
    if (!validFlags(flags)) { err = "regex: unsupported flags (expected i, m, s, x, g)"; return nullptr; }
    string normalized = flags; std::sort(normalized.begin(), normalized.end()); normalized.erase(std::unique(normalized.begin(), normalized.end()), normalized.end());
    string key = std::to_string(pattern.size()) + ":" + pattern + std::to_string(normalized.size()) + ":" + normalized;
    {
        std::lock_guard<std::mutex> l(g_cacheMutex);
        auto it = g_cache.find(key);
        if (it != g_cache.end()) return &it->second;
    }
    std::regex::flag_type fl = parseFlags(normalized);
    string processed = rewriteFlags(pattern, normalized), rewritten;
    std::map<string, int> named;
    bool hasNamed = rewriteNamedGroups(processed, rewritten, named);
    const string &usePattern = hasNamed ? rewritten : processed;
    try {
        Compiled c;
        c.re.assign(usePattern, fl);
        c.named = std::move(named);
        c.hasNamed = hasNamed;
        std::lock_guard<std::mutex> l(g_cacheMutex);
        auto res = g_cache.emplace(key, std::move(c));
        return &res.first->second;
    } catch (const std::regex_error &e) {
        err = string("regex: invalid pattern (") + e.what() + ")";
        return nullptr;
    }
}

// ---- Piskra-facing functions -------------------------------------------------

PValue *biRegexCompile(PEnv *, int64_t n, PValue **a) {
    string pattern, flags;
    if (!resolvePattern(a, n, 0, pattern, flags))
        p_raise(P_ERR_TYPE, "regex.compile: pattern must be a string or handle");
    if (n > 1 && !strArg(a, n, 1, flags)) p_raise(P_ERR_TYPE, "regex.compile: flags must be a string");
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    PValue *m = p_map();
    p_index_set_string(m, "pattern", strOut(pattern));
    p_index_set_string(m, "flags", strOut(flags));
    return m;
}

PValue *biRegexEscape(PEnv *, int64_t n, PValue **a) {
    string s;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.escape: expects a string");
    string out;
    out.reserve(s.size() + 8);
    static const char *special = "[](){}.*+?^$\\|*-";
    for (char c : s) {
        if (c != 0 && strchr(special, c)) out += '\\';
        out += c;
    }
    return strOut(out);
}

PValue *biRegexMatch(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.match: expects (text, pattern)");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.match: pattern must be a string or handle");
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    try { return p_bool((int64_t)std::regex_match(s, c->re)); }
    catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return p_nil();
}

PValue *biRegexSearch(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.search: expects (text, pattern)");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.search: pattern must be a string or handle");
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    try { return p_bool((int64_t)std::regex_search(s, c->re)); }
    catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return p_nil();
}

// Build a match-object map from an std::smatch.
PValue *matchObject(const std::smatch &m, const Compiled *c) {
    PValue *obj = p_map();
    p_index_set_string(obj, "match", strOut(m.str(0)));
    PValue *groups = p_list();
    for (size_t i = 1; i < m.size(); i++) p_list_add(groups, strOut(m.str(i)));
    p_index_set_string(obj, "groups", groups);
    p_index_set_string(obj, "start", p_int((long long)m.position(0)));
    p_index_set_string(obj, "end", p_int((long long)(m.position(0) + m.length(0))));
    PValue *named = p_map();
    if (c && c->hasNamed) {
        for (const auto &kv : c->named) {
            int idx = kv.second;
            if (idx >= 0 && (size_t)idx < m.size())
                p_index_set_string(named, kv.first.c_str(), strOut(m.str(idx)));
        }
    }
    p_index_set_string(obj, "named", named);
    return obj;
}

PValue *biRegexFind(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.find: expects (text, pattern)");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.find: pattern must be a string or handle");
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    try {
        std::smatch m;
        if (std::regex_search(s, m, c->re)) return matchObject(m, c);
        return p_nil();
    } catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return p_nil();
}

PValue *biRegexFindall(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.findall: expects (text, pattern)");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.findall: pattern must be a string or handle");
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    PValue *list = p_list();
    try {
        auto begin = std::sregex_iterator(s.begin(), s.end(), c->re);
        auto end = std::sregex_iterator();
        for (auto it = begin; it != end; ++it) p_list_add(list, strOut((*it).str(0)));
    } catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return list;
}

PValue *biRegexFinditer(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.finditer: expects (text, pattern)");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.finditer: pattern must be a string or handle");
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    PValue *list = p_list();
    try {
        auto begin = std::sregex_iterator(s.begin(), s.end(), c->re);
        auto end = std::sregex_iterator();
        for (auto it = begin; it != end; ++it) p_list_add(list, matchObject(*it, c));
    } catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return list;
}

PValue *biRegexSplit(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.split: expects (text, pattern[, limit])");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.split: pattern must be a string or handle");
    long long limit = -1;
    if (n > 2) {
        PValue *lv = p_deref(a[2]);
        if (lv && p_is_int(lv)) limit = p_as_int(lv);
    }
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    PValue *list = p_list();
    try {
        auto begin = std::sregex_iterator(s.begin(), s.end(), c->re);
        auto end = std::sregex_iterator();
        size_t pos = 0; long long count = 0;
        for (auto it = begin; it != end; ++it) {
            if (limit >= 0 && count >= limit) break;
            size_t start = (size_t)it->position();
            p_list_add(list, strOut(s.substr(pos, start - pos)));
            pos = start + (size_t)it->length();
            count++;
        }
        p_list_add(list, strOut(s.substr(pos)));
    } catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return list;
}

PValue *biRegexReplace(PEnv *, int64_t n, PValue **a) {
    string s, pattern, flags, repl;
    if (!strArg(a, n, 0, s)) p_raise(P_ERR_TYPE, "regex.replace: expects (text, pattern, replacement)");
    if (!resolvePattern(a, n, 1, pattern, flags)) p_raise(P_ERR_TYPE, "regex.replace: pattern must be a string or handle");
    if (!strArg(a, n, 2, repl)) p_raise(P_ERR_TYPE, "regex.replace: replacement must be a string");
    long long count = -1;
    if (n > 3) {
        PValue *cv = p_deref(a[3]);
        if (cv && p_is_int(cv)) count = p_as_int(cv);
    }
    string err;
    const Compiled *c = getCompiled(pattern, flags, err);
    if (!c) p_raise(P_ERR_TYPE, err.c_str());
    try {
        if (count < 0) {
            return strOut(std::regex_replace(s, c->re, repl));
        }
        // Manual replacement limited to `count` occurrences.
        string out;
        size_t pos = 0;
        long long done = 0;
        auto begin = std::sregex_iterator(s.begin(), s.end(), c->re);
        auto end = std::sregex_iterator();
        for (auto it = begin; it != end && done < count; ++it) {
            const std::smatch &m = *it;
            out.append(s, pos, m.position() - pos);
            out += m.format(repl);
            pos = m.position() + m.length();
            done++;
        }
        out.append(s, pos, string::npos);
        return strOut(out);
    } catch (const std::regex_error &e) { p_raise(P_ERR_TYPE, (string("regex: ") + e.what()).c_str()); }
    return p_nil();
}

PValue *regex_init(PEnv *env, int64_t, PValue **) {
    auto def = [&](const char *name, PFunction f, int64_t ar) {
        p_env_define(env, name, p_function(f, env, "", ar, 0, 0));
    };
    def("compile", biRegexCompile, 1);
    def("escape", biRegexEscape, 1);
    def("match", biRegexMatch, 2);
    def("search", biRegexSearch, 2);
    def("find", biRegexFind, 2);
    def("findall", biRegexFindall, 2);
    def("finditer", biRegexFinditer, 2);
    def("split", biRegexSplit, 2);
    def("replace", biRegexReplace, 3);
    return p_nil();
}

} // namespace

extern "C" void piskra_register_regex_builtin(void) {
    p_module_register("regex", "regex", regex_init,
        "compile,escape,match,search,find,findall,finditer,split,replace", 1);
}
