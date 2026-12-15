// raw.memory — safe low-level memory blocks for Piskra programs.
//
// Built into the runtime as the `raw` module's `memory` export (linked
// into a program only when it imports "raw"; see PISKRA_RAW_MEMORY in
// piskra_dynamic.c). The API is handle-based: alloc() returns an opaque
// integer handle and every operation validates the handle and the byte
// range against the block before touching it. Handles are never reused
// within a process, so use-after-free and double-free are reported as
// clean errors instead of corrupting memory. Accesses go through memcpy,
// so unaligned offsets are fine and there is no aliasing UB. `addr()`
// exposes the raw address as the documented escape hatch for interop
// with native code.
//
// All validation errors are raised after releasing the registry mutex:
// p_raise unwinds with longjmp, which would skip C++ destructors.

#include "piskra_dynamic.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace {

struct Block {
    unsigned char *ptr;
    size_t size;
};

std::mutex g_mutex;
std::unordered_map<long long, Block> g_blocks;
long long g_nextHandle = 1;

PValue *fail(long type, const char *message) {
    p_raise(type, message);
    return p_nil(); // unreachable: p_raise never returns
}

PValue *deref(PValue *v) { return v ? p_deref(v) : nullptr; }

bool intArg(PValue **a, long n, long i, long long &out) {
    if (n <= i) return false;
    PValue *v = deref(a[i]);
    if (!v || v->tag != V_INT) return false;
    out = v->as.integer;
    return true;
}

// Caller must NOT hold g_mutex (p_raise longjmps past destructors).
PValue *failInvalidHandle(const char *fn, long long handle) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "raw.memory.%s: invalid handle %lld", fn, handle);
    return fail(P_ERR_TYPE, msg);
}

PValue *failBounds(const char *fn, long long off, size_t access, size_t blockSize) {
    char msg[192];
    std::snprintf(msg, sizeof msg,
                  "raw.memory.%s: out of bounds (offset %lld, access %zu, block size %zu)",
                  fn, off, access, blockSize);
    return fail(P_ERR_INDEX, msg);
}

bool inRange(size_t blockSize, long long off, size_t len) {
    return off >= 0 && (unsigned long long)off <= blockSize &&
           len <= blockSize - (size_t)off;
}

// ---- alloc / free / realloc / size / addr ----

PValue *bi_alloc(PEnv *, long n, PValue **a) {
    long long size;
    if (!intArg(a, n, 0, size))
        return fail(P_ERR_TYPE, "raw.memory.alloc: expects an integer size");
    if (size < 1)
        return fail(P_ERR_TYPE, "raw.memory.alloc: size must be positive");
    void *ptr = std::calloc(1, (size_t)size);
    if (!ptr)
        return fail(P_ERR_MEMORY, "raw.memory.alloc: out of memory");
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)size};
    return p_int(handle);
}

PValue *bi_free(PEnv *, long n, PValue **a) {
    long long handle;
    if (!intArg(a, n, 0, handle))
        return fail(P_ERR_TYPE, "raw.memory.free: expects a handle");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("free", handle);
    }
    unsigned char *ptr = it->second.ptr;
    g_blocks.erase(it);
    g_mutex.unlock();
    std::free(ptr);
    return p_nil();
}

PValue *bi_realloc(PEnv *, long n, PValue **a) {
    long long handle, size;
    if (!intArg(a, n, 0, handle) || !intArg(a, n, 1, size))
        return fail(P_ERR_TYPE, "raw.memory.realloc: expects (handle, integer size)");
    if (size < 1)
        return fail(P_ERR_TYPE, "raw.memory.realloc: size must be positive");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("realloc", handle);
    }
    void *ptr = std::realloc(it->second.ptr, (size_t)size);
    if (!ptr) { // original block stays valid, per realloc semantics
        g_mutex.unlock();
        return fail(P_ERR_MEMORY, "raw.memory.realloc: out of memory");
    }
    it->second.ptr = (unsigned char *)ptr;
    it->second.size = (size_t)size;
    g_mutex.unlock();
    return p_int(handle);
}

PValue *bi_size(PEnv *, long n, PValue **a) {
    long long handle;
    if (!intArg(a, n, 0, handle))
        return fail(P_ERR_TYPE, "raw.memory.size: expects a handle");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("size", handle);
    }
    size_t size = it->second.size;
    g_mutex.unlock();
    return p_int((long long)size);
}

PValue *bi_addr(PEnv *, long n, PValue **a) {
    long long handle;
    if (!intArg(a, n, 0, handle))
        return fail(P_ERR_TYPE, "raw.memory.addr: expects a handle");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("addr", handle);
    }
    long long addr = (long long)(intptr_t)it->second.ptr;
    g_mutex.unlock();
    return p_int(addr);
}

// ---- typed reads/writes (memcpy-based: unaligned offsets are safe) ----

template <typename T>
PValue *readNum(PValue **a, long n, const char *fn) {
    long long handle, off;
    if (!intArg(a, n, 0, handle) || !intArg(a, n, 1, off))
        return fail(P_ERR_TYPE, "raw.memory: expects (handle, offset) integers");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle(fn, handle);
    }
    if (!inRange(it->second.size, off, sizeof(T))) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        return failBounds(fn, off, sizeof(T), blockSize);
    }
    T v;
    std::memcpy(&v, it->second.ptr + off, sizeof(T));
    g_mutex.unlock();
    if constexpr (std::is_floating_point<T>::value) return p_float((double)v);
    return p_int((long long)v); // U64 wraps to the int64 bit pattern
}

template <typename T>
PValue *writeNum(PValue **a, long n, const char *fn) {
    long long handle, off;
    if (!intArg(a, n, 0, handle) || !intArg(a, n, 1, off))
        return fail(P_ERR_TYPE, "raw.memory: expects (handle, offset) integers");
    T v;
    if constexpr (std::is_floating_point<T>::value) {
        PValue *raw = n > 2 ? deref(a[2]) : nullptr;
        if (!raw || (raw->tag != V_INT && raw->tag != V_FLOAT)) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.memory.%s: expects (handle, offset, value)", fn);
            return fail(P_ERR_TYPE, msg);
        }
        double d = raw->tag == V_INT ? (double)raw->as.integer : raw->as.real;
        v = (T)d;
    } else {
        long long val;
        if (!intArg(a, n, 2, val)) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.memory.%s: expects (handle, offset, integer value)", fn);
            return fail(P_ERR_TYPE, msg);
        }
        bool outOfRange = false;
        if constexpr (std::is_unsigned<T>::value) {
            // U64 accepts any int64 bit pattern so readU64/writeU64 round-trip.
            if constexpr (!std::is_same<T, uint64_t>::value)
                outOfRange = val < 0 ||
                             (unsigned long long)val >
                                 (unsigned long long)std::numeric_limits<T>::max();
        } else {
            outOfRange = val < (long long)std::numeric_limits<T>::min() ||
                         val > (long long)std::numeric_limits<T>::max();
        }
        if (outOfRange) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.memory.%s: value out of range", fn);
            return fail(P_ERR_TYPE, msg);
        }
        v = (T)val;
    }
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle(fn, handle);
    }
    if (!inRange(it->second.size, off, sizeof(T))) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        return failBounds(fn, off, sizeof(T), blockSize);
    }
    std::memcpy(it->second.ptr + off, &v, sizeof(T));
    g_mutex.unlock();
    return p_nil();
}

#define RAW_READ(name, type) \
    PValue *bi_read##name(PEnv *, long n, PValue **a) { return readNum<type>(a, n, "read" #name); }
#define RAW_WRITE(name, type) \
    PValue *bi_write##name(PEnv *, long n, PValue **a) { return writeNum<type>(a, n, "write" #name); }

RAW_READ(U8, uint8_t)
RAW_READ(I8, int8_t)
RAW_READ(U16, uint16_t)
RAW_READ(I16, int16_t)
RAW_READ(U32, uint32_t)
RAW_READ(I32, int32_t)
RAW_READ(U64, uint64_t)
RAW_READ(I64, int64_t)
RAW_READ(F32, float)
RAW_READ(F64, double)

RAW_WRITE(U8, uint8_t)
RAW_WRITE(I8, int8_t)
RAW_WRITE(U16, uint16_t)
RAW_WRITE(I16, int16_t)
RAW_WRITE(U32, uint32_t)
RAW_WRITE(I32, int32_t)
RAW_WRITE(U64, uint64_t)
RAW_WRITE(I64, int64_t)
RAW_WRITE(F32, float)
RAW_WRITE(F64, double)

// ---- bulk operations ----

PValue *bi_copy(PEnv *, long n, PValue **a) {
    long long dst, dstOff, src, srcOff, len;
    if (!intArg(a, n, 0, dst) || !intArg(a, n, 1, dstOff) || !intArg(a, n, 2, src) ||
        !intArg(a, n, 3, srcOff) || !intArg(a, n, 4, len))
        return fail(P_ERR_TYPE, "raw.memory.copy: expects (dst, dstOffset, src, srcOffset, length)");
    if (len < 0)
        return fail(P_ERR_TYPE, "raw.memory.copy: length must not be negative");
    g_mutex.lock();
    auto dit = g_blocks.find(dst);
    if (dit == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("copy", dst);
    }
    auto sit = g_blocks.find(src);
    if (sit == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("copy", src);
    }
    if (!inRange(dit->second.size, dstOff, (size_t)len)) {
        size_t blockSize = dit->second.size;
        g_mutex.unlock();
        return failBounds("copy", dstOff, (size_t)len, blockSize);
    }
    if (!inRange(sit->second.size, srcOff, (size_t)len)) {
        size_t blockSize = sit->second.size;
        g_mutex.unlock();
        return failBounds("copy", srcOff, (size_t)len, blockSize);
    }
    if (len)
        std::memmove(dit->second.ptr + dstOff, sit->second.ptr + srcOff, (size_t)len);
    g_mutex.unlock();
    return p_nil();
}

PValue *bi_set(PEnv *, long n, PValue **a) {
    long long handle, off, byte, len;
    if (!intArg(a, n, 0, handle) || !intArg(a, n, 1, off) || !intArg(a, n, 2, byte) ||
        !intArg(a, n, 3, len))
        return fail(P_ERR_TYPE, "raw.memory.set: expects (handle, offset, byte, length)");
    if (byte < 0 || byte > 255)
        return fail(P_ERR_TYPE, "raw.memory.set: byte out of range");
    if (len < 0)
        return fail(P_ERR_TYPE, "raw.memory.set: length must not be negative");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("set", handle);
    }
    if (!inRange(it->second.size, off, (size_t)len)) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        return failBounds("set", off, (size_t)len, blockSize);
    }
    if (len)
        std::memset(it->second.ptr + off, (int)byte, (size_t)len);
    g_mutex.unlock();
    return p_nil();
}

PValue *bi_readStr(PEnv *, long n, PValue **a) {
    long long handle, off;
    if (!intArg(a, n, 0, handle) || !intArg(a, n, 1, off))
        return fail(P_ERR_TYPE, "raw.memory.readStr: expects (handle, offset)");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("readStr", handle);
    }
    if (!inRange(it->second.size, off, 1)) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        return failBounds("readStr", off, 1, blockSize);
    }
    size_t size = it->second.size;
    const char *start = (const char *)it->second.ptr + off;
    const char *nul = (const char *)std::memchr(start, 0, size - (size_t)off);
    if (!nul) {
        g_mutex.unlock();
        return fail(P_ERR_INDEX, "raw.memory.readStr: unterminated string in block");
    }
    long len = (long)(nul - start);
    std::string copy(start, (size_t)len); // under lock: block may be freed by another thread after
    g_mutex.unlock();
    return p_string_len(copy.data(), (long)copy.size());
}

PValue *bi_writeStr(PEnv *, long n, PValue **a) {
    long long handle, off;
    if (!intArg(a, n, 0, handle) || !intArg(a, n, 1, off))
        return fail(P_ERR_TYPE, "raw.memory.writeStr: expects (handle, offset, string)");
    PValue *s = n > 2 ? deref(a[2]) : nullptr;
    if (!s || s->tag != V_STRING)
        return fail(P_ERR_TYPE, "raw.memory.writeStr: expects (handle, offset, string)");
    const char *data = s->as.string.data;
    size_t need = (size_t)s->as.string.len + 1; // payload + NUL
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("writeStr", handle);
    }
    if (!inRange(it->second.size, off, need)) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        return failBounds("writeStr", off, need, blockSize);
    }
    std::memcpy(it->second.ptr + off, data, need - 1);
    it->second.ptr[off + need - 1] = 0;
    g_mutex.unlock();
    return p_nil();
}

PValue *raw_init(PEnv *env, long, PValue **) {
    PValue *memory = p_map();
    auto def = [&](const char *name, PFunction fn, long params) {
        p_index_set_string(memory, name, p_function(fn, env, "", params, 0, 0));
    };
    def("alloc", bi_alloc, 1);
    def("free", bi_free, 1);
    def("realloc", bi_realloc, 2);
    def("size", bi_size, 1);
    def("addr", bi_addr, 1);
    def("copy", bi_copy, 5);
    def("set", bi_set, 4);
    def("readStr", bi_readStr, 2);
    def("writeStr", bi_writeStr, 3);
    def("readU8", bi_readU8, 2);
    def("readI8", bi_readI8, 2);
    def("readU16", bi_readU16, 2);
    def("readI16", bi_readI16, 2);
    def("readU32", bi_readU32, 2);
    def("readI32", bi_readI32, 2);
    def("readU64", bi_readU64, 2);
    def("readI64", bi_readI64, 2);
    def("readF32", bi_readF32, 2);
    def("readF64", bi_readF64, 2);
    def("writeU8", bi_writeU8, 3);
    def("writeI8", bi_writeI8, 3);
    def("writeU16", bi_writeU16, 3);
    def("writeI16", bi_writeI16, 3);
    def("writeU32", bi_writeU32, 3);
    def("writeI32", bi_writeI32, 3);
    def("writeU64", bi_writeU64, 3);
    def("writeI64", bi_writeI64, 3);
    def("writeF32", bi_writeF32, 3);
    def("writeF64", bi_writeF64, 3);
    p_env_define(env, "memory", memory);
    return p_nil();
}

} // namespace

extern "C" void piskra_register_raw_builtin(void) {
    p_module_register("raw", "raw", raw_init, "memory", 1);
}
