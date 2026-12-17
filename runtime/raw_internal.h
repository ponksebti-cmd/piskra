#pragma once
// Shared helpers for the built-in `raw` module implementation files
// (raw_memory.cpp, raw_os.cpp, raw_fs.cpp, raw_sync.cpp, raw_net.cpp,
// raw_ffi.cpp). Internal C++-linkage helpers, not part of the public
// runtime API in piskra_dynamic.h. Validation errors are raised after
// releasing any registry mutex: p_raise unwinds with longjmp, which
// would skip C++ destructors.

#include "piskra_dynamic.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#define RAW_WINDOWS 1
#else
#define RAW_WINDOWS 0
#endif

namespace rawi {

// Borrowed deref (V_REF -> cell contents); nullptr stays nullptr.
inline PValue *deref(PValue *v) { return v ? p_deref(v) : nullptr; }

// p_raise never returns; abort() keeps compilers from warning.
[[noreturn]] inline void fail(int64_t type, const char *message) {
    p_raise(type, message);
    std::abort();
}

inline bool intArg(PValue **a, int64_t n, int64_t i, long long &out) {
    if (n <= i) return false;
    PValue *v = deref(a[i]);
    if (!v || !p_is_int(v)) return false;
    out = p_as_int(v);
    return true;
}

inline bool numArg(PValue **a, int64_t n, int64_t i, double &out) {
    if (n <= i) return false;
    PValue *v = deref(a[i]);
    if (!v) return false;
    if (p_is_int(v)) { out = (double)p_as_int(v); return true; }
    if (p_is_float(v)) { out = v->as.real; return true; }
    return false;
}

// Borrowed view of a Piskra string arg; valid while the value stays alive
// (argumentsor other roots during a native call).
inline bool strArg(PValue **a, int64_t n, int64_t i, const char **data, size_t *len) {
    if (n <= i) return false;
    PValue *v = deref(a[i]);
    if (!v || !p_is_string(v)) return false;
    *data = v->as.string.data;
    *len = (size_t)v->as.string.len;
    return true;
}

// List introspection. listGet returns a registered owned value (1-based
// storage in the runtime is hidden here); copy out under a mark/pop.
inline int64_t listLen(PValue *v) {
    v = deref(v);
    if (!v || !p_is_list(v)) return -1;
    return (int64_t)v->as.list.len;
}

inline PValue *listGet(PValue *list, int64_t zeroBased) {
    return p_index_int(list, (long long)zeroBased + 1);
}

inline bool listStrArg(PValue *list, int64_t i, std::string &out) {
    int64_t mark = p_mark();
    PValue *v = listGet(list, i);
    PValue *d = deref(v);
    bool ok = d && p_is_string(d);
    if (ok) out.assign(d->as.string.data, (size_t)d->as.string.len);
    p_pop(mark); // releases the registered temporary (never p_release own() values)
    return ok;
}

inline bool listIntArg(PValue *list, int64_t i, long long &out) {
    int64_t mark = p_mark();
    PValue *v = listGet(list, i);
    PValue *d = deref(v);
    bool ok = d && p_is_int(d);
    if (ok) out = p_as_int(d);
    p_pop(mark);
    return ok;
}

inline PValue *makeStr(const char *data, size_t len) {
    return p_string_len(data, (int64_t)len);
}
inline PValue *makeStr(const std::string &s) {
    return p_string_len(s.data(), (int64_t)s.size());
}

// ---- cross-file memory registry access (implemented in raw_memory.cpp) ----
void memLock();
void memUnlock();
// Requires memLock() held; false when the handle is unknown.
bool memFind(long long handle, unsigned char **ptr, size_t *size);
bool memIsValid(long long handle);

} // namespace rawi

// Namespace definers, one per raw_*.cpp, called by raw_init_all.
void raw_memory_define(PEnv *env);
void raw_os_define(PEnv *env);
void raw_fs_define(PEnv *env);
void raw_sync_define(PEnv *env);
void raw_net_define(PEnv *env);
void raw_ffi_define(PEnv *env);
