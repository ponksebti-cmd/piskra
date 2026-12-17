// raw.memory — safe low-level memory blocks for Piskra programs.
//
// Part of the built-in `raw` module (linked into a program only when it
// imports "raw"; see PISKRA_RAW_MEMORY in piskra_dynamic.c). The core API
// is handle-based: alloc() returns an opaque integer handle and every
// operation validates the handle and the byte range against the block
// before touching it. Handles are never reused within a process, so
// use-after-free and double-free are reported as clean errors instead of
// corrupting memory. Typed accesses go through memcpy, so unaligned
// offsets are fine and there is no aliasing UB.
//
// On top of the safe core there are deliberate escape hatches for FFI
// interop: addrOf/peek/poke work with raw addresses (unchecked, except
// for a null check), and pack/unpack lay out C-struct-shaped bytes.
//
// All validation errors are raised after releasing the registry mutex:
// p_raise unwinds with longjmp, which would skip C++ destructors.

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if !RAW_WINDOWS
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <stdlib.h> // arc4random_buf
#elif defined(__linux__)
#include <sys/random.h>
#endif
#else
#include <windows.h>
#include <bcrypt.h>
#include <malloc.h>
#endif

namespace {

enum BlockKind { BK_HEAP = 0, BK_MMAP = 1, BK_FILEMAP = 2, BK_ALIGNED = 3 };

struct Block {
    unsigned char *ptr;
    size_t size;
    int kind = BK_HEAP;
    long long fd = -1;     // POSIX fd (filemap); Win: file HANDLE here
    void *mapHandle = nullptr; // Win: file-mapping HANDLE
};

std::mutex g_mutex;
std::unordered_map<long long, Block> g_blocks;
long long g_nextHandle = 1;

bool hostIsBE() {
    const uint32_t x = 1;
    return ((const unsigned char *)&x)[0] == 0;
}

void freeBlock(Block &b) {
#if RAW_WINDOWS
    if (b.kind == BK_FILEMAP) {
        if (b.ptr) UnmapViewOfFile(b.ptr);
        if (b.mapHandle) CloseHandle((HANDLE)b.mapHandle);
        if (b.fd >= 0) CloseHandle((HANDLE)(intptr_t)b.fd);
    } else if (b.kind == BK_ALIGNED) {
        _aligned_free(b.ptr);
    } else {
        std::free(b.ptr);
    }
#else
    if (b.kind == BK_MMAP || b.kind == BK_FILEMAP) {
        if (b.ptr && b.ptr != MAP_FAILED) munmap(b.ptr, b.size);
        if (b.kind == BK_FILEMAP && b.fd >= 0) close((int)b.fd);
    } else {
        std::free(b.ptr);
    }
#endif
    b.ptr = nullptr;
    b.fd = -1;
    b.mapHandle = nullptr;
}

PValue *failInvalidHandle(const char *fn, long long handle) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "raw.memory.%s: invalid handle %lld", fn, handle);
    rawi::fail(P_ERR_TYPE, msg);
}

PValue *failBounds(const char *fn, long long off, size_t access, size_t blockSize) {
    char msg[192];
    std::snprintf(msg, sizeof msg,
                  "raw.memory.%s: out of bounds (offset %lld, access %zu, block size %zu)",
                  fn, off, access, blockSize);
    rawi::fail(P_ERR_INDEX, msg);
}

bool inRange(size_t blockSize, long long off, size_t len) {
    return off >= 0 && (unsigned long long)off <= blockSize &&
           len <= blockSize - (size_t)off;
}

// Inserts an owned heap copy of `data` and returns its handle (-1 on OOM).
long long insertCopy(const unsigned char *data, size_t len) {
    unsigned char *ptr = (unsigned char *)std::malloc(len ? len : 1);
    if (!ptr) return -1;
    if (len) std::memcpy(ptr, data, len);
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{ptr, len, BK_HEAP, -1, nullptr};
    return handle;
}

// ---- alloc / free / realloc / size / addr ----

PValue *bi_alloc(PEnv *, int64_t n, PValue **a) {
    long long size;
    if (!rawi::intArg(a, n, 0, size))
        rawi::fail(P_ERR_TYPE, "raw.memory.alloc: expects an integer size");
    if (size < 1)
        rawi::fail(P_ERR_TYPE, "raw.memory.alloc: size must be positive");
    void *ptr = std::calloc(1, (size_t)size);
    if (!ptr)
        rawi::fail(P_ERR_MEMORY, "raw.memory.alloc: out of memory");
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)size, BK_HEAP, -1, nullptr};
    return p_int(handle);
}

PValue *bi_free(PEnv *, int64_t n, PValue **a) {
    long long handle;
    if (!rawi::intArg(a, n, 0, handle))
        rawi::fail(P_ERR_TYPE, "raw.memory.free: expects a handle");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("free", handle);
    }
    Block block = it->second;
    g_blocks.erase(it);
    g_mutex.unlock();
    freeBlock(block);
    return p_nil();
}

PValue *bi_realloc(PEnv *, int64_t n, PValue **a) {
    long long handle, size;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, size))
        rawi::fail(P_ERR_TYPE, "raw.memory.realloc: expects (handle, integer size)");
    if (size < 1)
        rawi::fail(P_ERR_TYPE, "raw.memory.realloc: size must be positive");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("realloc", handle);
    }
#if RAW_WINDOWS
    if (it->second.kind == BK_ALIGNED) {
        g_mutex.unlock();
        rawi::fail(P_ERR_TYPE, "raw.memory.realloc: aligned blocks cannot be reallocated (free and alloc)");
    }
#endif
    if (it->second.kind == BK_MMAP || it->second.kind == BK_FILEMAP) {
        g_mutex.unlock();
        rawi::fail(P_ERR_TYPE, "raw.memory.realloc: memory-mapped blocks cannot be reallocated");
    }
    void *ptr = std::realloc(it->second.ptr, (size_t)size);
    if (!ptr) { // original block stays valid, per realloc semantics
        g_mutex.unlock();
        rawi::fail(P_ERR_MEMORY, "raw.memory.realloc: out of memory");
    }
    if ((size_t)size > it->second.size)
        std::memset((unsigned char *)ptr + it->second.size, 0, (size_t)size - it->second.size);
    it->second.ptr = (unsigned char *)ptr;
    it->second.size = (size_t)size;
    g_mutex.unlock();
    return p_int(handle);
}

PValue *bi_size(PEnv *, int64_t n, PValue **a) {
    long long handle;
    if (!rawi::intArg(a, n, 0, handle))
        rawi::fail(P_ERR_TYPE, "raw.memory.size: expects a handle");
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

PValue *bi_addr(PEnv *, int64_t n, PValue **a) {
    long long handle;
    if (!rawi::intArg(a, n, 0, handle))
        rawi::fail(P_ERR_TYPE, "raw.memory.addr: expects a handle");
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

PValue *bi_addrOf(PEnv *, int64_t n, PValue **a) {
    long long handle, off = 0;
    if (!rawi::intArg(a, n, 0, handle))
        rawi::fail(P_ERR_TYPE, "raw.memory.addrOf: expects (handle[, offset])");
    if (n > 1 && !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory.addrOf: offset must be an integer");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("addrOf", handle);
    }
    if (!inRange(it->second.size, off, 0)) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        return failBounds("addrOf", off, 0, blockSize);
    }
    long long addr = (long long)(intptr_t)(it->second.ptr + off);
    g_mutex.unlock();
    return p_int(addr);
}

PValue *bi_kind(PEnv *, int64_t n, PValue **a) {
    long long handle;
    if (!rawi::intArg(a, n, 0, handle))
        rawi::fail(P_ERR_TYPE, "raw.memory.kind: expects a handle");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("kind", handle);
    }
    int kind = it->second.kind;
    g_mutex.unlock();
    switch (kind) {
        case BK_MMAP: return p_string("mmap");
        case BK_FILEMAP: return p_string("filemap");
        case BK_ALIGNED: return p_string("aligned");
        default: return p_string("heap");
    }
}

// ---- typed reads/writes on handles (memcpy-based) ----

template <typename T>
PValue *readNum(PValue **a, int64_t n, const char *fn) {
    long long handle, off;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory: expects (handle, offset) integers");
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

// Extracts and range-checks a typed value from argument idx (raises on error).
template <typename T>
T extractValue(PValue **a, int64_t n, int64_t idx, const char *fn) {
    T v;
    if constexpr (std::is_floating_point<T>::value) {
        double d;
        if (!rawi::numArg(a, n, idx, d)) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.memory.%s: expects a numeric value", fn);
            rawi::fail(P_ERR_TYPE, msg);
        }
        v = (T)d;
    } else {
        long long val;
        if (!rawi::intArg(a, n, idx, val)) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.memory.%s: expects an integer value", fn);
            rawi::fail(P_ERR_TYPE, msg);
        }
        bool outOfRange = false;
        if constexpr (std::is_unsigned<T>::value) {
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
            rawi::fail(P_ERR_TYPE, msg);
        }
        v = (T)val;
    }
    return v;
}

template <typename T>
PValue *writeNum(PValue **a, int64_t n, const char *fn) {
    long long handle, off;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory: expects (handle, offset) integers");
    T v = extractValue<T>(a, n, 2, fn);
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
    PValue *bi_read##name(PEnv *, int64_t n, PValue **a) { return readNum<type>(a, n, "read" #name); }
#define RAW_WRITE(name, type) \
    PValue *bi_write##name(PEnv *, int64_t n, PValue **a) { return writeNum<type>(a, n, "write" #name); }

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

// ---- peek/poke: unchecked access at a raw address (FFI escape hatch) ----

template <typename T>
PValue *peekNum(PValue **a, int64_t n, const char *fn) {
    long long addr;
    if (!rawi::intArg(a, n, 0, addr))
        rawi::fail(P_ERR_TYPE, "raw.memory: expects an address integer");
    if (addr == 0) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "raw.memory.%s: null address", fn);
        rawi::fail(P_ERR_TYPE, msg);
    }
    T v;
    std::memcpy(&v, (const void *)(intptr_t)addr, sizeof(T));
    if constexpr (std::is_floating_point<T>::value) return p_float((double)v);
    return p_int((long long)v);
}

template <typename T>
PValue *pokeNum(PValue **a, int64_t n, const char *fn) {
    long long addr;
    if (!rawi::intArg(a, n, 0, addr))
        rawi::fail(P_ERR_TYPE, "raw.memory: expects an address integer");
    if (addr == 0) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "raw.memory.%s: null address", fn);
        rawi::fail(P_ERR_TYPE, msg);
    }
    T v = extractValue<T>(a, n, 1, fn);
    std::memcpy((void *)(intptr_t)addr, &v, sizeof(T));
    return p_nil();
}

#define RAW_PEEK(name, type) \
    PValue *bi_peek##name(PEnv *, int64_t n, PValue **a) { return peekNum<type>(a, n, "peek" #name); }
#define RAW_POKE(name, type) \
    PValue *bi_poke##name(PEnv *, int64_t n, PValue **a) { return pokeNum<type>(a, n, "poke" #name); }

RAW_PEEK(U8, uint8_t)
RAW_PEEK(I8, int8_t)
RAW_PEEK(U16, uint16_t)
RAW_PEEK(I16, int16_t)
RAW_PEEK(U32, uint32_t)
RAW_PEEK(I32, int32_t)
RAW_PEEK(U64, uint64_t)
RAW_PEEK(I64, int64_t)
RAW_PEEK(F32, float)
RAW_PEEK(F64, double)

RAW_POKE(U8, uint8_t)
RAW_POKE(I8, int8_t)
RAW_POKE(U16, uint16_t)
RAW_POKE(I16, int16_t)
RAW_POKE(U32, uint32_t)
RAW_POKE(I32, int32_t)
RAW_POKE(U64, uint64_t)
RAW_POKE(I64, int64_t)
RAW_POKE(F32, float)
RAW_POKE(F64, double)

// ---- explicit-endian reads/writes (host order is NOT assumed) ----

inline unsigned long long loadEndian(const unsigned char *src, size_t size, bool be) {
    unsigned long long u = 0;
    if (be) {
        for (size_t i = 0; i < size; i++) u = (u << 8) | src[i];
    } else {
        for (size_t i = 0; i < size; i++) u |= (unsigned long long)src[i] << (8 * i);
    }
    return u;
}

inline void storeEndian(unsigned char *dst, unsigned long long bits, size_t size, bool be) {
    if (be) {
        for (size_t i = 0; i < size; i++) dst[i] = (unsigned char)(bits >> (8 * (size - 1 - i)));
    } else {
        for (size_t i = 0; i < size; i++) dst[i] = (unsigned char)(bits >> (8 * i));
    }
}

template <typename T>
PValue *readEndian(PValue **a, int64_t n, const char *fn, bool be) {
    long long handle, off;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory: expects (handle, offset) integers");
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
    unsigned long long bits = loadEndian(it->second.ptr + off, sizeof(T), be);
    g_mutex.unlock();
    T v;
    std::memcpy(&v, &bits, sizeof(T));
    if constexpr (std::is_floating_point<T>::value) return p_float((double)v);
    return p_int((long long)v);
}

template <typename T>
PValue *writeEndian(PValue **a, int64_t n, const char *fn, bool be) {
    long long handle, off;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory: expects (handle, offset) integers");
    T v = extractValue<T>(a, n, 2, fn);
    unsigned long long bits = 0;
    std::memcpy(&bits, &v, sizeof(T));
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
    storeEndian(it->second.ptr + off, bits, sizeof(T), be);
    g_mutex.unlock();
    return p_nil();
}

#define RAW_READ_ENDIAN(name, type) \
    PValue *bi_read##name##LE(PEnv *, int64_t n, PValue **a) { return readEndian<type>(a, n, "read" #name "LE", false); } \
    PValue *bi_read##name##BE(PEnv *, int64_t n, PValue **a) { return readEndian<type>(a, n, "read" #name "BE", true); }
#define RAW_WRITE_ENDIAN(name, type) \
    PValue *bi_write##name##LE(PEnv *, int64_t n, PValue **a) { return writeEndian<type>(a, n, "write" #name "LE", false); } \
    PValue *bi_write##name##BE(PEnv *, int64_t n, PValue **a) { return writeEndian<type>(a, n, "write" #name "BE", true); }

RAW_READ_ENDIAN(U16, uint16_t)
RAW_READ_ENDIAN(I16, int16_t)
RAW_READ_ENDIAN(U32, uint32_t)
RAW_READ_ENDIAN(I32, int32_t)
RAW_READ_ENDIAN(U64, uint64_t)
RAW_READ_ENDIAN(I64, int64_t)
RAW_READ_ENDIAN(F32, float)
RAW_READ_ENDIAN(F64, double)
RAW_WRITE_ENDIAN(U16, uint16_t)
RAW_WRITE_ENDIAN(I16, int16_t)
RAW_WRITE_ENDIAN(U32, uint32_t)
RAW_WRITE_ENDIAN(I32, int32_t)
RAW_WRITE_ENDIAN(U64, uint64_t)
RAW_WRITE_ENDIAN(I64, int64_t)
RAW_WRITE_ENDIAN(F32, float)
RAW_WRITE_ENDIAN(F64, double)

// ---- bulk operations ----

PValue *bi_copy(PEnv *, int64_t n, PValue **a) {
    long long dst, dstOff, src, srcOff, len;
    if (!rawi::intArg(a, n, 0, dst) || !rawi::intArg(a, n, 1, dstOff) || !rawi::intArg(a, n, 2, src) ||
        !rawi::intArg(a, n, 3, srcOff) || !rawi::intArg(a, n, 4, len))
        rawi::fail(P_ERR_TYPE, "raw.memory.copy: expects (dst, dstOffset, src, srcOffset, length)");
    if (len < 0)
        rawi::fail(P_ERR_TYPE, "raw.memory.copy: length must not be negative");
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

PValue *bi_set(PEnv *, int64_t n, PValue **a) {
    long long handle, off, byte, len;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off) || !rawi::intArg(a, n, 2, byte) ||
        !rawi::intArg(a, n, 3, len))
        rawi::fail(P_ERR_TYPE, "raw.memory.set: expects (handle, offset, byte, length)");
    if (byte < 0 || byte > 255)
        rawi::fail(P_ERR_TYPE, "raw.memory.set: byte out of range");
    if (len < 0)
        rawi::fail(P_ERR_TYPE, "raw.memory.set: length must not be negative");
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

PValue *bi_readStr(PEnv *, int64_t n, PValue **a) {
    long long handle, off;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory.readStr: expects (handle, offset)");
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
        rawi::fail(P_ERR_INDEX, "raw.memory.readStr: unterminated string in block");
    }
    std::string copy(start, (size_t)(nul - start)); // under lock: block may be freed by another thread after
    g_mutex.unlock();
    return p_string_len(copy.data(), (int64_t)copy.size());
}

PValue *bi_writeStr(PEnv *, int64_t n, PValue **a) {
    long long handle, off;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.memory.writeStr: expects (handle, offset, string)");
    const char *data;
    size_t slen;
    if (!rawi::strArg(a, n, 2, &data, &slen))
        rawi::fail(P_ERR_TYPE, "raw.memory.writeStr: expects (handle, offset, string)");
    size_t need = slen + 1; // payload + NUL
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
    std::memcpy(it->second.ptr + off, data, slen);
    it->second.ptr[off + slen] = 0;
    g_mutex.unlock();
    return p_nil();
}

PValue *bi_allocStr(PEnv *, int64_t n, PValue **a) {
    const char *data;
    size_t len;
    if (!rawi::strArg(a, n, 0, &data, &len))
        rawi::fail(P_ERR_TYPE, "raw.memory.allocStr: expects a string");
    std::vector<unsigned char> buf(len + 1);
    if (len) std::memcpy(buf.data(), data, len);
    buf[len] = 0;
    long long handle = insertCopy(buf.data(), buf.size());
    if (handle < 0)
        rawi::fail(P_ERR_MEMORY, "raw.memory.allocStr: out of memory");
    return p_int(handle);
}

// Copies a validated byte range out of a block (lock released before return).
std::vector<unsigned char> copyOut(long long handle, long long off, size_t len, const char *fn) {
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        char msg[160];
        std::snprintf(msg, sizeof msg, "raw.memory.%s: invalid handle %lld", fn, handle);
        rawi::fail(P_ERR_TYPE, msg);
    }
    if (!inRange(it->second.size, off, len)) {
        size_t blockSize = it->second.size;
        g_mutex.unlock();
        char msg[192];
        std::snprintf(msg, sizeof msg,
                      "raw.memory.%s: out of bounds (offset %lld, access %zu, block size %zu)",
                      fn, off, len, blockSize);
        rawi::fail(P_ERR_INDEX, msg);
    }
    std::vector<unsigned char> out(len);
    if (len) std::memcpy(out.data(), it->second.ptr + off, len);
    g_mutex.unlock();
    return out;
}

// ---- alternate allocators: aligned, mmap, file mapping, protection ----

PValue *bi_alignedAlloc(PEnv *, int64_t n, PValue **a) {
    long long size, align;
    if (!rawi::intArg(a, n, 0, size) || !rawi::intArg(a, n, 1, align))
        rawi::fail(P_ERR_TYPE, "raw.memory.alignedAlloc: expects (size, alignment)");
    if (size < 1)
        rawi::fail(P_ERR_TYPE, "raw.memory.alignedAlloc: size must be positive");
    if (align < 16 || align > 4096 || (align & (align - 1)) != 0)
        rawi::fail(P_ERR_TYPE, "raw.memory.alignedAlloc: alignment must be a power of two in [16, 4096]");
    void *ptr = nullptr;
#if RAW_WINDOWS
    ptr = _aligned_malloc((size_t)size, (size_t)align);
    int kind = BK_ALIGNED;
#else
    if (posix_memalign(&ptr, (size_t)align, (size_t)size) != 0) ptr = nullptr;
    int kind = BK_HEAP;
#endif
    if (!ptr)
        rawi::fail(P_ERR_MEMORY, "raw.memory.alignedAlloc: out of memory");
    std::memset(ptr, 0, (size_t)size);
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)size, kind, -1, nullptr};
    return p_int(handle);
}

PValue *bi_mapAnon(PEnv *, int64_t n, PValue **a) {
    long long size;
    if (!rawi::intArg(a, n, 0, size))
        rawi::fail(P_ERR_TYPE, "raw.memory.mapAnon: expects an integer size");
    if (size < 1)
        rawi::fail(P_ERR_TYPE, "raw.memory.mapAnon: size must be positive");
#if RAW_WINDOWS
    void *ptr = VirtualAlloc(nullptr, (size_t)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!ptr)
        rawi::fail(P_ERR_MEMORY, "raw.memory.mapAnon: out of memory");
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)size, BK_MMAP, -1, nullptr};
#else
    void *ptr = mmap(nullptr, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED)
        rawi::fail(P_ERR_MEMORY, "raw.memory.mapAnon: mmap failed");
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)size, BK_MMAP, -1, nullptr};
#endif
    return p_int(handle);
}

PValue *bi_mapFile(PEnv *, int64_t n, PValue **a) {
    const char *data;
    size_t len;
    if (!rawi::strArg(a, n, 0, &data, &len))
        rawi::fail(P_ERR_TYPE, "raw.memory.mapFile: expects a path string");
    std::string path(data, len);
#if RAW_WINDOWS
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        char msg[512];
        std::snprintf(msg, sizeof msg, "raw.memory.mapFile: cannot open '%s'", path.c_str());
        rawi::fail(P_ERR_IO, msg);
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(file, &sz) || sz.QuadPart <= 0) {
        CloseHandle(file);
        char msg[512];
        std::snprintf(msg, sizeof msg, "raw.memory.mapFile: '%s' is empty or invalid", path.c_str());
        rawi::fail(P_ERR_IO, msg);
    }
    HANDLE map = CreateFileMappingA(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    void *ptr = map ? MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)sz.QuadPart) : nullptr;
    if (!ptr) {
        if (map) CloseHandle(map);
        CloseHandle(file);
        char msg[512];
        std::snprintf(msg, sizeof msg, "raw.memory.mapFile: mapping '%s' failed", path.c_str());
        rawi::fail(P_ERR_IO, msg);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)sz.QuadPart, BK_FILEMAP,
                             (long long)(intptr_t)file, (void *)map};
#else
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
        char msg[512];
        std::snprintf(msg, sizeof msg, "raw.memory.mapFile: cannot open '%s'", path.c_str());
        rawi::fail(P_ERR_IO, msg);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        char msg[512];
        std::snprintf(msg, sizeof msg, "raw.memory.mapFile: '%s' is empty or invalid", path.c_str());
        rawi::fail(P_ERR_IO, msg);
    }
    void *ptr = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        rawi::fail(P_ERR_IO, "raw.memory.mapFile: mmap failed");
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    long long handle = g_nextHandle++;
    g_blocks[handle] = Block{(unsigned char *)ptr, (size_t)st.st_size, BK_FILEMAP, fd, nullptr};
#endif
    return p_int(handle);
}

PValue *bi_protect(PEnv *, int64_t n, PValue **a) {
    long long handle, prot;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, prot))
        rawi::fail(P_ERR_TYPE, "raw.memory.protect: expects (handle, protection flags)");
    if (prot < 0 || prot > 7)
        rawi::fail(P_ERR_TYPE, "raw.memory.protect: flags must combine PROT_READ/PROT_WRITE/PROT_EXEC");
    g_mutex.lock();
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) {
        g_mutex.unlock();
        return failInvalidHandle("protect", handle);
    }
    unsigned char *ptr = it->second.ptr;
    size_t size = it->second.size;
    g_mutex.unlock();
#if RAW_WINDOWS
    DWORD page = PAGE_NOACCESS;
    bool r = prot & 1, w = prot & 2, x = prot & 4;
    if (r && w && x) page = PAGE_EXECUTE_READWRITE;
    else if (r && x) page = PAGE_EXECUTE_READ;
    else if (w && x) page = PAGE_EXECUTE_READWRITE;
    else if (x) page = PAGE_EXECUTE;
    else if (r && w) page = PAGE_READWRITE;
    else if (r) page = PAGE_READONLY;
    else if (w) page = PAGE_READWRITE;
    DWORD old = 0;
    if (!VirtualProtect(ptr, size, page, &old))
        rawi::fail(P_ERR_MEMORY, "raw.memory.protect: VirtualProtect failed");
#else
    if (mprotect(ptr, size, (int)prot) != 0)
        rawi::fail(P_ERR_MEMORY, "raw.memory.protect: mprotect failed");
#endif
    return p_nil();
}

PValue *bi_pageSize(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return p_int((long long)si.dwPageSize);
#else
    int64_t ps = sysconf(_SC_PAGESIZE);
    return p_int((long long)(ps > 0 ? ps : 4096));
#endif
}

// ---- struct pack/unpack (Python-struct-style format strings) ----
// Prefix: '<' little-endian packed, '>' big-endian packed, '=' host order
// packed, '@' (default) host order with C natural alignment + tail padding.
// Items: [count]type — b B h H i I l L q Q f d (scalars), P (pointer-sized
// unsigned), c (single byte), s (count bytes of string), x (pad byte).

struct FmtField {
    char type;
    int64_t count; // for s/x/c; 1 for scalars
    size_t offset;
    size_t size; // bytes occupied
};

struct FmtLayout {
    bool be = false;     // effective byte order (true = big-endian)
    bool aligned = false; // '@' mode
    std::vector<FmtField> fields;
    size_t total = 0;
    int64_t valueArgs = 0; // arguments consumed by pack (excluding fmt)
};

struct ScalarInfo {
    size_t size;
    int cls; // 0 signed int, 1 unsigned int, 2 float
};

bool scalarInfo(char t, ScalarInfo &out) {
    switch (t) {
        case 'b': out = {1, 0}; return true;
        case 'B': out = {1, 1}; return true;
        case 'h': out = {2, 0}; return true;
        case 'H': out = {2, 1}; return true;
        case 'i': out = {4, 0}; return true;
        case 'I': out = {4, 1}; return true;
        case 'l': out = {sizeof(int64_t), 0}; return true;
        case 'L': out = {sizeof(int64_t), 1}; return true;
        case 'q': out = {8, 0}; return true;
        case 'Q': out = {8, 1}; return true;
        case 'P': out = {sizeof(void *), 1}; return true;
        case 'f': out = {4, 2}; return true;
        case 'd': out = {8, 2}; return true;
        default: return false;
    }
}

size_t alignUp(size_t v, size_t a) { return a <= 1 ? v : (v + a - 1) / a * a; }

bool parseFmt(const char *fmt, FmtLayout &L, std::string &err) {
    size_t i = 0;
    char mode = '@';
    if (fmt[0] == '<' || fmt[0] == '>' || fmt[0] == '=' || fmt[0] == '@') {
        mode = fmt[0];
        i = 1;
    }
    L.aligned = mode == '@';
    L.be = mode == '>' || ((mode == '=' || mode == '@') && hostIsBE());
    size_t off = 0;
    size_t maxAlign = 1;
    while (fmt[i]) {
        if (fmt[i] == ' ' || fmt[i] == '\t') { i++; continue; }
        int64_t count = -1;
        if (fmt[i] >= '0' && fmt[i] <= '9') {
            count = 0;
            while (fmt[i] >= '0' && fmt[i] <= '9') count = count * 10 + (fmt[i++] - '0');
        }
        char t = fmt[i];
        if (!t) { err = "trailing count without a type"; return false; }
        i++;
        if (t == 'x') {
            int64_t cnt = count < 0 ? 1 : count;
            L.fields.push_back(FmtField{t, cnt, off, (size_t)cnt});
            off += (size_t)cnt;
            continue;
        }
        if (t == 's') {
            int64_t cnt = count < 0 ? 1 : count;
            L.fields.push_back(FmtField{t, cnt, off, (size_t)cnt});
            off += (size_t)cnt;
            L.valueArgs++;
            continue;
        }
        if (t == 'c') {
            if (count > 1) { err = "'c' takes no count"; return false; }
            L.fields.push_back(FmtField{t, 1, off, 1});
            off += 1;
            L.valueArgs++;
            continue;
        }
        ScalarInfo info;
        if (!scalarInfo(t, info)) {
            err = std::string("unknown type '") + t + "'";
            return false;
        }
        int64_t cnt = count < 0 ? 1 : count;
        for (int64_t k = 0; k < cnt; k++) {
            if (L.aligned) {
                off = alignUp(off, info.size);
                if (info.size > maxAlign) maxAlign = info.size;
            }
            L.fields.push_back(FmtField{t, 1, off, info.size});
            off += info.size;
            L.valueArgs++;
        }
    }
    if (L.aligned) off = alignUp(off, maxAlign);
    L.total = off;
    return true;
}

void appendU64(unsigned char *dst, unsigned long long bits, size_t size, bool be) {
    storeEndian(dst, bits, size, be);
}

bool rangeOK(unsigned long long mag, long long signedVal, size_t size, int cls) {
    if (cls == 2) return true;
    if (cls == 1) { // unsigned: any wrapped bit pattern is fine
        if (size >= 8) return true;
        return mag < (1ULL << (8 * size));
    }
    // signed
    if (size >= 8) return true;
    long long lim = (long long)((1ULL << (8 * size - 1)) - 1);
    long long lo = -lim - 1;
    return signedVal >= lo && signedVal <= lim;
}

PValue *bi_pack(PEnv *, int64_t n, PValue **a) {
    const char *fmtData;
    size_t fmtLen;
    if (!rawi::strArg(a, n, 0, &fmtData, &fmtLen))
        rawi::fail(P_ERR_TYPE, "raw.memory.pack: expects (format, values...)");
    std::string fmt(fmtData, fmtLen);
    FmtLayout L;
    std::string err;
    if (!parseFmt(fmt.c_str(), L, err)) {
        char msg[256];
        std::snprintf(msg, sizeof msg, "raw.memory.pack: bad format: %s", err.c_str());
        rawi::fail(P_ERR_TYPE, msg);
    }
    if (n - 1 != L.valueArgs)
        rawi::fail(P_ERR_TYPE, "raw.memory.pack: wrong number of values for format");
    std::vector<unsigned char> buf(L.total, 0);
    int64_t arg = 1;
    for (const FmtField &f : L.fields) {
        unsigned char *dst = buf.data() + f.offset;
        if (f.type == 'x') continue;
        if (f.type == 's') {
            const char *data;
            size_t len;
            if (!rawi::strArg(a, n, arg++, &data, &len))
                rawi::fail(P_ERR_TYPE, "raw.memory.pack: 's' expects a string value");
            size_t take = len < (size_t)f.count ? len : (size_t)f.count;
            if (take) std::memcpy(dst, data, take);
            continue;
        }
        if (f.type == 'c') {
            long long v;
            const char *data;
            size_t len;
            if (rawi::intArg(a, n, arg, v)) {
                dst[0] = (unsigned char)v;
            } else if (rawi::strArg(a, n, arg, &data, &len) && len >= 1) {
                dst[0] = (unsigned char)data[0];
            } else {
                rawi::fail(P_ERR_TYPE, "raw.memory.pack: 'c' expects a byte integer or a 1-character string");
            }
            arg++;
            continue;
        }
        ScalarInfo info;
        scalarInfo(f.type, info);
        if (info.cls == 2) {
            double d;
            if (!rawi::numArg(a, n, arg, d))
                rawi::fail(P_ERR_TYPE, "raw.memory.pack: float field expects a numeric value");
            unsigned long long bits = 0;
            if (info.size == 4) { float fv = (float)d; uint32_t u; std::memcpy(&u, &fv, 4); bits = u; }
            else { double dv = d; std::memcpy(&bits, &dv, 8); }
            appendU64(dst, bits, info.size, L.be);
        } else {
            long long v;
            if (!rawi::intArg(a, n, arg, v))
                rawi::fail(P_ERR_TYPE, "raw.memory.pack: integer field expects an integer value");
            if (!rangeOK((unsigned long long)v, v, info.size, info.cls))
                rawi::fail(P_ERR_TYPE, "raw.memory.pack: integer value out of range");
            appendU64(dst, (unsigned long long)v, info.size, L.be);
        }
        arg++;
    }
    long long handle = insertCopy(buf.data(), buf.size());
    if (handle < 0)
        rawi::fail(P_ERR_MEMORY, "raw.memory.pack: out of memory");
    return p_int(handle);
}

PValue *bi_unpack(PEnv *, int64_t n, PValue **a) {
    const char *fmtData;
    size_t fmtLen;
    long long handle, off = 0;
    if (!rawi::strArg(a, n, 0, &fmtData, &fmtLen) || !rawi::intArg(a, n, 1, handle))
        rawi::fail(P_ERR_TYPE, "raw.memory.unpack: expects (format, handle[, offset])");
    if (n > 2 && !rawi::intArg(a, n, 2, off))
        rawi::fail(P_ERR_TYPE, "raw.memory.unpack: offset must be an integer");
    std::string fmt(fmtData, fmtLen);
    FmtLayout L;
    std::string err;
    if (!parseFmt(fmt.c_str(), L, err)) {
        char msg[256];
        std::snprintf(msg, sizeof msg, "raw.memory.unpack: bad format: %s", err.c_str());
        rawi::fail(P_ERR_TYPE, msg);
    }
    std::vector<unsigned char> buf = copyOut(handle, off, L.total, "unpack");
    PValue *list = p_list();
    for (const FmtField &f : L.fields) {
        const unsigned char *src = buf.data() + f.offset;
        if (f.type == 'x') continue;
        if (f.type == 's') {
            p_list_add(list, p_string_len((const char *)src, (int64_t)f.count));
            continue;
        }
        if (f.type == 'c') {
            p_list_add(list, p_int((long long)src[0]));
            continue;
        }
        ScalarInfo info;
        scalarInfo(f.type, info);
        unsigned long long bits = loadEndian(src, info.size, L.be);
        if (info.cls == 2) {
            double d;
            if (info.size == 4) { uint32_t u = (uint32_t)bits; float fv; std::memcpy(&fv, &u, 4); d = fv; }
            else { std::memcpy(&d, &bits, 8); }
            p_list_add(list, p_float(d));
        } else if (info.cls == 0) {
            long long v = (long long)bits;
            if (info.size < 8 && (bits >> (8 * info.size - 1)) & 1ULL)
                v = (long long)(bits | (~0ULL << (8 * info.size)));
            p_list_add(list, p_int(v));
        } else {
            p_list_add(list, p_int((long long)bits)); // u64 wraps to bit pattern
        }
    }
    return list;
}

PValue *bi_fmtSize(PEnv *, int64_t n, PValue **a) {
    const char *fmtData;
    size_t fmtLen;
    if (!rawi::strArg(a, n, 0, &fmtData, &fmtLen))
        rawi::fail(P_ERR_TYPE, "raw.memory.fmtSize: expects a format string");
    std::string fmt(fmtData, fmtLen);
    FmtLayout L;
    std::string err;
    if (!parseFmt(fmt.c_str(), L, err)) {
        char msg[256];
        std::snprintf(msg, sizeof msg, "raw.memory.fmtSize: bad format: %s", err.c_str());
        rawi::fail(P_ERR_TYPE, msg);
    }
    return p_int((long long)L.total);
}

// ---- OS randomness, hex, base64 ----

PValue *bi_randomBytes(PEnv *, int64_t n, PValue **a) {
    long long count;
    if (!rawi::intArg(a, n, 0, count) || count < 0 || count > (64LL << 20))
        rawi::fail(P_ERR_TYPE, "raw.memory.randomBytes: expects a byte count in [0, 64MiB]");
    std::vector<unsigned char> buf((size_t)count);
    bool ok = false;
#if RAW_WINDOWS
    ok = BCryptGenRandom(nullptr, buf.data(), (ULONG)buf.size(),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
#if defined(__linux__)
    {
        size_t got = 0;
        ok = true;
        while (got < buf.size()) {
            ssize_t r = getrandom(buf.data() + got, buf.size() - got, 0);
            if (r < 0) { if (errno == EINTR) continue; ok = false; break; }
            got += (size_t)r;
        }
    }
#elif defined(__APPLE__)
    if (!buf.empty()) arc4random_buf(buf.data(), buf.size());
    ok = true;
#endif
    if (!ok) { // /dev/urandom fallback
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            size_t got = 0;
            ok = true;
            while (got < buf.size()) {
                ssize_t r = read(fd, buf.data() + got, buf.size() - got);
                if (r < 0) { if (errno == EINTR) continue; ok = false; break; }
                if (r == 0) { ok = false; break; }
                got += (size_t)r;
            }
            close(fd);
        }
    }
#endif
    if (!ok)
        rawi::fail(P_ERR_IO, "raw.memory.randomBytes: OS randomness unavailable");
    return p_string_len((const char *)buf.data(), (int64_t)buf.size());
}

PValue *bi_hex(PEnv *, int64_t n, PValue **a) {
    long long handle, off, len;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off) || !rawi::intArg(a, n, 2, len) || len < 0)
        rawi::fail(P_ERR_TYPE, "raw.memory.hex: expects (handle, offset, length)");
    std::vector<unsigned char> bytes = copyOut(handle, off, (size_t)len, "hex");
    static const char *digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (unsigned char b : bytes) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 15]);
    }
    return rawi::makeStr(out);
}

PValue *bi_fromHex(PEnv *, int64_t n, PValue **a) {
    const char *data;
    size_t len;
    if (!rawi::strArg(a, n, 0, &data, &len))
        rawi::fail(P_ERR_TYPE, "raw.memory.fromHex: expects a string");
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    // Whitespace is ignored.
    std::string clean;
    for (size_t i = 0; i < len; i++)
        if (data[i] != ' ' && data[i] != '\t' && data[i] != '\n' && data[i] != '\r') clean.push_back(data[i]);
    if (clean.size() % 2 != 0)
        rawi::fail(P_ERR_TYPE, "raw.memory.fromHex: odd number of hex digits");
    std::vector<unsigned char> out(clean.size() / 2);
    for (size_t i = 0; i < out.size(); i++) {
        int hi = nib(clean[2 * i]), lo = nib(clean[2 * i + 1]);
        if (hi < 0 || lo < 0)
            rawi::fail(P_ERR_TYPE, "raw.memory.fromHex: invalid hex digit");
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    long long handle = insertCopy(out.data(), out.size());
    if (handle < 0)
        rawi::fail(P_ERR_MEMORY, "raw.memory.fromHex: out of memory");
    return p_int(handle);
}

PValue *bi_base64(PEnv *, int64_t n, PValue **a) {
    long long handle, off, len;
    if (!rawi::intArg(a, n, 0, handle) || !rawi::intArg(a, n, 1, off) || !rawi::intArg(a, n, 2, len) || len < 0)
        rawi::fail(P_ERR_TYPE, "raw.memory.base64: expects (handle, offset, length)");
    std::vector<unsigned char> bytes = copyOut(handle, off, (size_t)len, "base64");
    static const char *alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        size_t rem = bytes.size() - i;
        uint32_t v = (uint32_t)bytes[i] << 16;
        if (rem > 1) v |= (uint32_t)bytes[i + 1] << 8;
        if (rem > 2) v |= bytes[i + 2];
        out.push_back(alpha[(v >> 18) & 63]);
        out.push_back(alpha[(v >> 12) & 63]);
        out.push_back(rem > 1 ? alpha[(v >> 6) & 63] : '=');
        out.push_back(rem > 2 ? alpha[v & 63] : '=');
    }
    return rawi::makeStr(out);
}

PValue *bi_fromBase64(PEnv *, int64_t n, PValue **a) {
    const char *data;
    size_t len;
    if (!rawi::strArg(a, n, 0, &data, &len))
        rawi::fail(P_ERR_TYPE, "raw.memory.fromBase64: expects a string");
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        if (c == '-') return 62; // url-safe tolerated
        if (c == '_') return 63;
        return -1;
    };
    std::string clean;
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        clean.push_back(c);
    }
    size_t pad = 0;
    while (!clean.empty() && clean.back() == '=') { pad++; clean.pop_back(); }
    if (clean.size() % 4 == 1 || pad > 2)
        rawi::fail(P_ERR_TYPE, "raw.memory.fromBase64: invalid base64 length");
    std::vector<unsigned char> out;
    size_t i = 0;
    while (i + 4 <= clean.size()) {
        int a = val(clean[i]), b = val(clean[i + 1]), c = val(clean[i + 2]), d = val(clean[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0)
            rawi::fail(P_ERR_TYPE, "raw.memory.fromBase64: invalid base64 character");
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        out.push_back((unsigned char)(v >> 16));
        out.push_back((unsigned char)(v >> 8));
        out.push_back((unsigned char)v);
        i += 4;
    }
    size_t rem = clean.size() - i;
    if (rem == 2 || rem == 3) {
        int a = val(clean[i]), b = val(clean[i + 1]);
        int c = rem == 3 ? val(clean[i + 2]) : 0;
        if (a < 0 || b < 0 || c < 0)
            rawi::fail(P_ERR_TYPE, "raw.memory.fromBase64: invalid base64 character");
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6);
        out.push_back((unsigned char)(v >> 16));
        if (rem == 3) out.push_back((unsigned char)(v >> 8));
    } else if (rem != 0) {
        rawi::fail(P_ERR_TYPE, "raw.memory.fromBase64: invalid base64 length");
    }
    long long handle = insertCopy(out.data(), out.size());
    if (handle < 0)
        rawi::fail(P_ERR_MEMORY, "raw.memory.fromBase64: out of memory");
    return p_int(handle);
}

PValue *raw_init_all(PEnv *env, int64_t, PValue **) {
    raw_memory_define(env);
    raw_os_define(env);
    raw_fs_define(env);
    raw_sync_define(env);
    raw_net_define(env);
    raw_ffi_define(env);
    return p_nil();
}

} // namespace

namespace rawi {

void memLock() { g_mutex.lock(); }
void memUnlock() { g_mutex.unlock(); }

bool memFind(long long handle, unsigned char **ptr, size_t *size) {
    auto it = g_blocks.find(handle);
    if (it == g_blocks.end()) return false;
    *ptr = it->second.ptr;
    *size = it->second.size;
    return true;
}

bool memIsValid(long long handle) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_blocks.find(handle) != g_blocks.end();
}

} // namespace rawi

void raw_memory_define(PEnv *env) {
    PValue *memory = p_map();
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(memory, name, p_function(fn, env, "", params, 0, 0));
    };
    def("alloc", bi_alloc, 1);
    def("free", bi_free, 1);
    def("realloc", bi_realloc, 2);
    def("size", bi_size, 1);
    def("addr", bi_addr, 1);
    def("addrOf", bi_addrOf, 2);
    def("kind", bi_kind, 1);
    def("copy", bi_copy, 5);
    def("set", bi_set, 4);
    def("readStr", bi_readStr, 2);
    def("writeStr", bi_writeStr, 3);
    def("allocStr", bi_allocStr, 1);
    def("alignedAlloc", bi_alignedAlloc, 2);
    def("mapAnon", bi_mapAnon, 1);
    def("mapFile", bi_mapFile, 1);
    def("protect", bi_protect, 2);
    def("pageSize", bi_pageSize, 0);
    def("pack", bi_pack, -1);
    def("unpack", bi_unpack, -1);
    def("fmtSize", bi_fmtSize, 1);
    def("randomBytes", bi_randomBytes, 1);
    def("hex", bi_hex, 3);
    def("fromHex", bi_fromHex, 1);
    def("base64", bi_base64, 3);
    def("fromBase64", bi_fromBase64, 1);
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
    // Explicit-endian accessors.
    def("readU16LE", bi_readU16LE, 2); def("readU16BE", bi_readU16BE, 2);
    def("readI16LE", bi_readI16LE, 2); def("readI16BE", bi_readI16BE, 2);
    def("readU32LE", bi_readU32LE, 2); def("readU32BE", bi_readU32BE, 2);
    def("readI32LE", bi_readI32LE, 2); def("readI32BE", bi_readI32BE, 2);
    def("readU64LE", bi_readU64LE, 2); def("readU64BE", bi_readU64BE, 2);
    def("readI64LE", bi_readI64LE, 2); def("readI64BE", bi_readI64BE, 2);
    def("readF32LE", bi_readF32LE, 2); def("readF32BE", bi_readF32BE, 2);
    def("readF64LE", bi_readF64LE, 2); def("readF64BE", bi_readF64BE, 2);
    def("writeU16LE", bi_writeU16LE, 3); def("writeU16BE", bi_writeU16BE, 3);
    def("writeI16LE", bi_writeI16LE, 3); def("writeI16BE", bi_writeI16BE, 3);
    def("writeU32LE", bi_writeU32LE, 3); def("writeU32BE", bi_writeU32BE, 3);
    def("writeI32LE", bi_writeI32LE, 3); def("writeI32BE", bi_writeI32BE, 3);
    def("writeU64LE", bi_writeU64LE, 3); def("writeU64BE", bi_writeU64BE, 3);
    def("writeI64LE", bi_writeI64LE, 3); def("writeI64BE", bi_writeI64BE, 3);
    def("writeF32LE", bi_writeF32LE, 3); def("writeF32BE", bi_writeF32BE, 3);
    def("writeF64LE", bi_writeF64LE, 3); def("writeF64BE", bi_writeF64BE, 3);
    // Unchecked raw-address access (peek/poke).
    def("peekU8", bi_peekU8, 1); def("peekI8", bi_peekI8, 1);
    def("peekU16", bi_peekU16, 1); def("peekI16", bi_peekI16, 1);
    def("peekU32", bi_peekU32, 1); def("peekI32", bi_peekI32, 1);
    def("peekU64", bi_peekU64, 1); def("peekI64", bi_peekI64, 1);
    def("peekF32", bi_peekF32, 1); def("peekF64", bi_peekF64, 1);
    def("pokeU8", bi_pokeU8, 2); def("pokeI8", bi_pokeI8, 2);
    def("pokeU16", bi_pokeU16, 2); def("pokeI16", bi_pokeU16, 2);
    def("pokeU32", bi_pokeU32, 2); def("pokeI32", bi_pokeI32, 2);
    def("pokeU64", bi_pokeU64, 2); def("pokeI64", bi_pokeU64, 2);
    def("pokeF32", bi_pokeF32, 2); def("pokeF64", bi_pokeF64, 2);
    // Protection flags (memory.PROT_READ etc.), our own bit values.
    p_index_set_string(memory, "PROT_NONE", p_int(0));
    p_index_set_string(memory, "PROT_READ", p_int(1));
    p_index_set_string(memory, "PROT_WRITE", p_int(2));
    p_index_set_string(memory, "PROT_EXEC", p_int(4));
    p_env_define(env, "memory", memory);
}

extern "C" void piskra_register_raw_builtin(void) {
    p_module_register("raw", "raw", raw_init_all, "memory,os,fs,ffi,net,sync", 1);
}
