// raw.sync — mutexes, condition variables, semaphores, rwlocks, and
// atomic operations on raw.memory blocks. Thread-safety primitives are
// implemented with std:: primitives so semantics are identical on every
// platform. Note: locking blocks the OS thread; use from `thread
// function`s (in async fibers they stall the event loop's thread).

#include "piskra_dynamic.h"
#include "raw_internal.h"

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <unordered_map>

#if !RAW_WINDOWS
#include <pthread.h>
#else
#include <windows.h>
#endif

namespace {

enum SyncKind { SK_MUTEX, SK_RMUTEX, SK_COND, SK_SEM, SK_RWLOCK };

struct SemState {
    std::mutex mutex;
    std::condition_variable cv;
    int64_t count;
};

struct RwState {
    std::mutex mutex;
    std::condition_variable readCv;
    std::condition_variable writeCv;
    int64_t readers = 0;
    int64_t writersWaiting = 0;
    bool writer = false;
};

struct SyncObj {
    SyncKind kind;
    void *obj;
};

std::mutex g_mutex;
std::unordered_map<long long, SyncObj> g_objs;
long long g_nextHandle = 1;

[[noreturn]] void failInvalid(const char *fn, long long h) {
    char msg[160];
    std::snprintf(msg, sizeof msg, "raw.sync.%s: invalid handle %lld", fn, h);
    rawi::fail(P_ERR_TYPE, msg);
}

[[noreturn]] void failKind(const char *fn, const char *want) {
    rawi::fail(P_ERR_TYPE, (std::string("raw.sync.") + fn + ": expected " + want).c_str());
}

SyncObj findObj(long long h, const char *fn) {
    g_mutex.lock();
    auto it = g_objs.find(h);
    SyncObj o;
    bool found = it != g_objs.end();
    if (found) o = it->second;
    g_mutex.unlock();
    if (!found) failInvalid(fn, h);
    return o;
}

long long handleArg(PValue **a, int64_t n, int64_t i, const char *fn) {
    long long h;
    if (!rawi::intArg(a, n, i, h)) {
        std::string msg = std::string("raw.sync.") + fn + ": expects a sync handle";
        rawi::fail(P_ERR_TYPE, msg.c_str());
    }
    return h;
}

long long registerObj(SyncKind kind, void *obj) {
    std::lock_guard<std::mutex> lock(g_mutex);
    long long h = g_nextHandle++;
    g_objs[h] = SyncObj{kind, obj};
    return h;
}

PValue *bi_mutex(PEnv *, int64_t, PValue **) {
    return p_int(registerObj(SK_MUTEX, new std::mutex()));
}

PValue *bi_rmutex(PEnv *, int64_t, PValue **) {
    return p_int(registerObj(SK_RMUTEX, new std::recursive_mutex()));
}

PValue *bi_lock(PEnv *, int64_t n, PValue **a) {
    long long h = handleArg(a, n, 0, "lock");
    SyncObj o = findObj(h, "lock");
    if (o.kind == SK_MUTEX) ((std::mutex *)o.obj)->lock();
    else if (o.kind == SK_RMUTEX) ((std::recursive_mutex *)o.obj)->lock();
    else failKind("lock", "a mutex");
    return p_nil();
}

PValue *bi_unlock(PEnv *, int64_t n, PValue **a) {
    long long h = handleArg(a, n, 0, "unlock");
    SyncObj o = findObj(h, "unlock");
    if (o.kind == SK_MUTEX) ((std::mutex *)o.obj)->unlock();
    else if (o.kind == SK_RMUTEX) ((std::recursive_mutex *)o.obj)->unlock();
    else failKind("unlock", "a mutex");
    return p_nil();
}

PValue *bi_tryLock(PEnv *, int64_t n, PValue **a) {
    long long h = handleArg(a, n, 0, "tryLock");
    SyncObj o = findObj(h, "tryLock");
    if (o.kind == SK_MUTEX) return p_bool(((std::mutex *)o.obj)->try_lock() ? 1 : 0);
    if (o.kind == SK_RMUTEX) return p_bool(((std::recursive_mutex *)o.obj)->try_lock() ? 1 : 0);
    failKind("tryLock", "a mutex");
}

// ---- condition variables ----

PValue *bi_condvar(PEnv *, int64_t, PValue **) {
    return p_int(registerObj(SK_COND, new std::condition_variable()));
}

SyncObj condOf(PValue **a, int64_t n, int64_t i, const char *fn) {
    SyncObj o = findObj(handleArg(a, n, i, fn), fn);
    if (o.kind != SK_COND) failKind(fn, "a condition variable");
    return o;
}

std::mutex *plainMutexOf(PValue **a, int64_t n, int64_t i, const char *fn) {
    SyncObj o = findObj(handleArg(a, n, i, fn), fn);
    if (o.kind != SK_MUTEX) failKind(fn, "a mutex from sync.mutex() (condvar wait needs a non-recursive mutex)");
    return (std::mutex *)o.obj;
}

PValue *bi_condWait(PEnv *, int64_t n, PValue **a) {
    auto *cv = (std::condition_variable *)condOf(a, n, 0, "condWait").obj;
    std::mutex *m = plainMutexOf(a, n, 1, "condWait");
    std::unique_lock<std::mutex> lk(*m, std::adopt_lock); // caller holds it
    cv->wait(lk);
    lk.release(); // mutex is locked again on return, like pthread_cond_wait
    return p_nil();
}

PValue *bi_condWaitTimeout(PEnv *, int64_t n, PValue **a) {
    auto *cv = (std::condition_variable *)condOf(a, n, 0, "condWaitTimeout").obj;
    std::mutex *m = plainMutexOf(a, n, 1, "condWaitTimeout");
    double secs;
    if (!rawi::numArg(a, n, 2, secs) || secs < 0)
        rawi::fail(P_ERR_TYPE, "raw.sync.condWaitTimeout: expects (condvar, mutex, timeoutSeconds)");
    std::unique_lock<std::mutex> lk(*m, std::adopt_lock);
    auto res = cv->wait_for(lk, std::chrono::duration<double>(secs));
    lk.release();
    return p_bool(res == std::cv_status::timeout ? 0 : 1); // true = signaled, false = timed out
}

PValue *bi_condSignal(PEnv *, int64_t n, PValue **a) {
    auto *cv = (std::condition_variable *)condOf(a, n, 0, "condSignal").obj;
    cv->notify_one();
    return p_nil();
}

PValue *bi_condBroadcast(PEnv *, int64_t n, PValue **a) {
    auto *cv = (std::condition_variable *)condOf(a, n, 0, "condBroadcast").obj;
    cv->notify_all();
    return p_nil();
}

// ---- semaphores ----

PValue *bi_semaphore(PEnv *, int64_t n, PValue **a) {
    long long initial = 0;
    if (n > 0 && !rawi::intArg(a, n, 0, initial))
        rawi::fail(P_ERR_TYPE, "raw.sync.semaphore: expects an initial count");
    if (initial < 0)
        rawi::fail(P_ERR_TYPE, "raw.sync.semaphore: initial count must not be negative");
    SemState *s = new SemState();
    s->count = (int64_t)initial;
    return p_int(registerObj(SK_SEM, s));
}

SemState *semOf(PValue **a, int64_t n, const char *fn) {
    SyncObj o = findObj(handleArg(a, n, 0, fn), fn);
    if (o.kind != SK_SEM) failKind(fn, "a semaphore");
    return (SemState *)o.obj;
}

PValue *bi_semWait(PEnv *, int64_t n, PValue **a) {
    SemState *s = semOf(a, n, "semWait");
    std::unique_lock<std::mutex> lk(s->mutex);
    s->cv.wait(lk, [&] { return s->count > 0; });
    s->count--;
    return p_nil();
}

PValue *bi_semTryWait(PEnv *, int64_t n, PValue **a) {
    SemState *s = semOf(a, n, "semTryWait");
    std::lock_guard<std::mutex> lk(s->mutex);
    if (s->count <= 0) return p_bool(0);
    s->count--;
    return p_bool(1);
}

PValue *bi_semPost(PEnv *, int64_t n, PValue **a) {
    SemState *s = semOf(a, n, "semPost");
    {
        std::lock_guard<std::mutex> lk(s->mutex);
        s->count++;
    }
    s->cv.notify_one();
    return p_nil();
}

// ---- read/write locks ----

PValue *bi_rwlock(PEnv *, int64_t, PValue **) {
    return p_int(registerObj(SK_RWLOCK, new RwState()));
}

RwState *rwOf(PValue **a, int64_t n, const char *fn) {
    SyncObj o = findObj(handleArg(a, n, 0, fn), fn);
    if (o.kind != SK_RWLOCK) failKind(fn, "a rwlock");
    return (RwState *)o.obj;
}

PValue *bi_readLock(PEnv *, int64_t n, PValue **a) {
    RwState *s = rwOf(a, n, "readLock");
    std::unique_lock<std::mutex> lk(s->mutex);
    s->readCv.wait(lk, [&] { return !s->writer && s->writersWaiting == 0; });
    s->readers++;
    return p_nil();
}

PValue *bi_writeLock(PEnv *, int64_t n, PValue **a) {
    RwState *s = rwOf(a, n, "writeLock");
    std::unique_lock<std::mutex> lk(s->mutex);
    s->writersWaiting++;
    s->writeCv.wait(lk, [&] { return !s->writer && s->readers == 0; });
    s->writersWaiting--;
    s->writer = true;
    return p_nil();
}

PValue *bi_readUnlock(PEnv *, int64_t n, PValue **a) {
    RwState *s = rwOf(a, n, "readUnlock");
    std::lock_guard<std::mutex> lk(s->mutex);
    if (s->readers > 0 && --s->readers == 0 && s->writersWaiting > 0)
        s->writeCv.notify_one();
    return p_nil();
}

PValue *bi_writeUnlock(PEnv *, int64_t n, PValue **a) {
    RwState *s = rwOf(a, n, "writeUnlock");
    std::lock_guard<std::mutex> lk(s->mutex);
    s->writer = false;
    if (s->writersWaiting > 0) s->writeCv.notify_one();
    else s->readCv.notify_all();
    return p_nil();
}

PValue *bi_tryReadLock(PEnv *, int64_t n, PValue **a) {
    RwState *s = rwOf(a, n, "tryReadLock");
    std::lock_guard<std::mutex> lk(s->mutex);
    if (s->writer || s->writersWaiting > 0) return p_bool(0);
    s->readers++;
    return p_bool(1);
}

PValue *bi_tryWriteLock(PEnv *, int64_t n, PValue **a) {
    RwState *s = rwOf(a, n, "tryWriteLock");
    std::lock_guard<std::mutex> lk(s->mutex);
    if (s->writer || s->readers > 0) return p_bool(0);
    s->writer = true;
    return p_bool(1);
}

// ---- destroy ----

PValue *bi_destroy(PEnv *, int64_t n, PValue **a) {
    long long h = handleArg(a, n, 0, "destroy");
    g_mutex.lock();
    auto it = g_objs.find(h);
    if (it == g_objs.end()) {
        g_mutex.unlock();
        failInvalid("destroy", h);
    }
    SyncObj o = it->second;
    g_objs.erase(it);
    g_mutex.unlock();
    switch (o.kind) {
        case SK_MUTEX: delete (std::mutex *)o.obj; break;
        case SK_RMUTEX: delete (std::recursive_mutex *)o.obj; break;
        case SK_COND: delete (std::condition_variable *)o.obj; break;
        case SK_SEM: delete (SemState *)o.obj; break;
        case SK_RWLOCK: delete (RwState *)o.obj; break;
    }
    return p_nil();
}

// ---- thread identity ----

PValue *bi_threadId(PEnv *, int64_t, PValue **) {
#if RAW_WINDOWS
    return p_int((long long)GetCurrentThreadId());
#else
    return p_int((long long)(uintptr_t)pthread_self());
#endif
}

// ---- atomics on raw.memory blocks (64-bit, 8-byte aligned) ----

long long *atomicSlot(PValue **a, int64_t n, const char *fn) {
    long long h, off;
    if (!rawi::intArg(a, n, 0, h) || !rawi::intArg(a, n, 1, off))
        rawi::fail(P_ERR_TYPE, "raw.sync: expects (handle, offset, ...)");
    rawi::memLock();
    unsigned char *ptr;
    size_t size;
    bool ok = rawi::memFind(h, &ptr, &size);
    if (!ok || off < 0 || (size_t)off + 8 > size || ((uintptr_t)(ptr + off) % 8) != 0) {
        size_t bs = ok ? size : 0;
        rawi::memUnlock();
        if (!ok) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "raw.sync.%s: invalid memory handle %lld", fn, h);
            rawi::fail(P_ERR_TYPE, msg);
        }
        char msg[220];
        std::snprintf(msg, sizeof msg,
                      "raw.sync.%s: offset %lld is not 8-byte aligned within the block (size %zu)",
                      fn, off, bs);
        rawi::fail(P_ERR_INDEX, msg);
    }
    // Caller uses the pointer while still holding the memory lock? No:
    // atomic ops below need the pointer after resolve. Holding the global
    // memory mutex across a single atomic op is fine and prevents free races.
    return (long long *)(ptr + off);
}

void atomicUnlock() { rawi::memUnlock(); }

PValue *bi_atomicLoad(PEnv *, int64_t n, PValue **a) {
    long long *p = atomicSlot(a, n, "atomicLoad");
#if RAW_WINDOWS
    long long v = InterlockedExchange64(p, *p);
#else
    long long v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
#endif
    atomicUnlock();
    return p_int(v);
}

PValue *bi_atomicStore(PEnv *, int64_t n, PValue **a) {
    long long v;
    if (!rawi::intArg(a, n, 2, v))
        rawi::fail(P_ERR_TYPE, "raw.sync.atomicStore: expects (handle, offset, value)");
    long long *p = atomicSlot(a, n, "atomicStore");
#if RAW_WINDOWS
    InterlockedExchange64(p, v);
#else
    __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
#endif
    atomicUnlock();
    return p_nil();
}

PValue *bi_atomicAdd(PEnv *, int64_t n, PValue **a) {
    long long v;
    if (!rawi::intArg(a, n, 2, v))
        rawi::fail(P_ERR_TYPE, "raw.sync.atomicAdd: expects (handle, offset, delta)");
    long long *p = atomicSlot(a, n, "atomicAdd");
#if RAW_WINDOWS
    long long nv = InterlockedAdd64(p, v);
#else
    long long nv = __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST);
#endif
    atomicUnlock();
    return p_int(nv);
}

PValue *bi_atomicSub(PEnv *, int64_t n, PValue **a) {
    long long v;
    if (!rawi::intArg(a, n, 2, v))
        rawi::fail(P_ERR_TYPE, "raw.sync.atomicSub: expects (handle, offset, delta)");
    long long *p = atomicSlot(a, n, "atomicSub");
#if RAW_WINDOWS
    long long nv = InterlockedAdd64(p, -v);
#else
    long long nv = __atomic_sub_fetch(p, v, __ATOMIC_SEQ_CST);
#endif
    atomicUnlock();
    return p_int(nv);
}

PValue *bi_atomicExchange(PEnv *, int64_t n, PValue **a) {
    long long v;
    if (!rawi::intArg(a, n, 2, v))
        rawi::fail(P_ERR_TYPE, "raw.sync.atomicExchange: expects (handle, offset, value)");
    long long *p = atomicSlot(a, n, "atomicExchange");
#if RAW_WINDOWS
    long long old = InterlockedExchange64(p, v);
#else
    long long old = __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
#endif
    atomicUnlock();
    return p_int(old);
}

PValue *bi_atomicCas(PEnv *, int64_t n, PValue **a) {
    long long expect, desired;
    if (!rawi::intArg(a, n, 2, expect) || !rawi::intArg(a, n, 3, desired))
        rawi::fail(P_ERR_TYPE, "raw.sync.atomicCas: expects (handle, offset, expected, desired)");
    long long *p = atomicSlot(a, n, "atomicCas");
    long long e = expect;
    bool ok;
#if RAW_WINDOWS
    ok = InterlockedCompareExchange64(p, desired, expect) == expect;
#else
    ok = __atomic_compare_exchange_n(p, &e, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#endif
    atomicUnlock();
    return p_bool(ok ? 1 : 0);
}

} // namespace

void raw_sync_define(PEnv *env) {
    PValue *sync = p_map();
    auto def = [&](const char *name, PFunction fn, int64_t params) {
        p_index_set_string(sync, name, p_function(fn, env, "", params, 0, 0));
    };
    def("mutex", bi_mutex, 0);
    def("rmutex", bi_rmutex, 0);
    def("lock", bi_lock, 1);
    def("unlock", bi_unlock, 1);
    def("tryLock", bi_tryLock, 1);
    def("condvar", bi_condvar, 0);
    def("condWait", bi_condWait, 2);
    def("condWaitTimeout", bi_condWaitTimeout, 3);
    def("condSignal", bi_condSignal, 1);
    def("condBroadcast", bi_condBroadcast, 1);
    def("semaphore", bi_semaphore, 1);
    def("semWait", bi_semWait, 1);
    def("semTryWait", bi_semTryWait, 1);
    def("semPost", bi_semPost, 1);
    def("rwlock", bi_rwlock, 0);
    def("readLock", bi_readLock, 1);
    def("writeLock", bi_writeLock, 1);
    def("readUnlock", bi_readUnlock, 1);
    def("writeUnlock", bi_writeUnlock, 1);
    def("tryReadLock", bi_tryReadLock, 1);
    def("tryWriteLock", bi_tryWriteLock, 1);
    def("destroy", bi_destroy, 1);
    def("threadId", bi_threadId, 0);
    def("atomicLoad", bi_atomicLoad, 2);
    def("atomicStore", bi_atomicStore, 3);
    def("atomicAdd", bi_atomicAdd, 3);
    def("atomicSub", bi_atomicSub, 3);
    def("atomicExchange", bi_atomicExchange, 3);
    def("atomicCas", bi_atomicCas, 4);
    p_env_define(env, "sync", sync);
}
