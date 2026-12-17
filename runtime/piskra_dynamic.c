#define _GNU_SOURCE
#include "piskra_dynamic.h"
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <limits.h>
#include <setjmp.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#if !defined(_WIN32)
#include <dlfcn.h> /* dlopen/dlsym for shared-library modules */
#endif
#if !defined(__x86_64__) && !defined(__aarch64__)
#if defined(_WIN32)
#error "piskra fibers require x86_64 or arm64 on Windows (no ucontext there)"
#endif
#include <ucontext.h>
#endif
#if defined(_WIN32)
#include <malloc.h> /* _aligned_malloc / _aligned_free */
#endif

/* ===========================================================================
   Piskra runtime.

   OWNERSHIP CONTRACT
   ------------------
   * raw_* constructors allocate an unregistered value with rc = 1 (or return
     an immortal singleton with rc < 0). Runtime-internal code uses raw_*
     helpers and releases anything it does not store or return.
   * Every exported p_* function returning PValue* returns an OWNED reference
     that is ALREADY REGISTERED on the calling thread's resource stack (via
     own()). Generated code never calls p_retain/p_release directly. p_env_new
     registers the environment the same way (as an environment resource).
   * Arguments are borrowed. Values stored into containers, environments,
     cells, closures or tasks are retained by the callee.
   * p_mark()/p_pop(mark) bracket statement and function scopes. On exception
     unwinding the resource stack is popped back to the handler mark, so all
     temporaries and frame environments of unwound scopes are released.
   * Reference cycles are reclaimed by the automatic cycle collector at safe
     points (statement pop when no native task is running) and at shutdown.
   =========================================================================== */

/* ---------- internal structures ---------- */
typedef struct EnvEntry {
    char *key;
    int ownsKey;
    PCell *cell; /* owned */
    struct EnvEntry *next;
} EnvEntry;

typedef struct Extension {
    char *name;
    PValue *function; /* owned */
    struct Extension *next;
} Extension;

struct Fiber;
struct PTask {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t completed;
    int finished, joining, joined, parallel, failed, isAsync, isPooled;
    PValue *result;   /* owned */
    PValue *error;    /* owned */
    PValue *function; /* owned */
    PValue **args;    /* owned refs */
    int64_t argc;
    struct Fiber *fiber;    /* async tasks only; owned by the event loop */
    struct Fiber *waiters;  /* fibers suspended awaiting this task */
    struct PTask *next;     /* global task list (shutdown/GC) */
    struct PTask *qnext;    /* pool work queue */
};

typedef struct PExcFrame {
    jmp_buf env;
    struct PExcFrame *prev;
    PValue *error; /* owned once thrown */
    int64_t resMark;
    struct PExcFrame *next; /* global list, for GC root scanning */
} PExcFrame;
static PExcFrame *excFrames;

enum { RES_VALUE = 0, RES_ENV = 1, RES_CELL = 2, RES_BUILDER = 3, RES_FREE = 4 };
typedef struct ResEntry { int kind; void *ptr; } ResEntry;

typedef struct ThreadState {
    ResEntry *entries;
    size_t len, cap;
    int gcDisabled;
    PExcFrame *excTop;
    int flowKind;      /* 0 none, 1 return, 2 break, 3 continue */
    PValue *flowValue; /* owned */
    PValue *metaGuardMaps[32];   /* maps whose self-referential hooks are firing */
    unsigned metaGuardMasks[32]; /* active-hook bitmask per guard slot */
    int metaGuardLen;
    struct ThreadState *next;
} ThreadState;

/* Fibers: lightweight cooperative tasks driven by a single event-loop
   thread. Each fiber has its own stack and its own ThreadState
   (temporaries, exception frames, flow slot), so suspending a fiber never
   disturbs another fiber's bookkeeping on the shared loop thread. */
typedef struct FiberCtx {
#if defined(_WIN32) && defined(__x86_64__)
    /* Microsoft x64 ABI: rdi/rsi are callee-saved (caller-saved on SysV). */
    void *sp, *rbx, *rbp, *rdi, *rsi, *r12, *r13, *r14, *r15, *arg;
    unsigned char xmm[10][16]; /* XMM6-XMM15 are callee-saved on Windows */
#elif defined(__x86_64__)
    void *sp, *rbx, *rbp, *r12, *r13, *r14, *r15, *arg;
#elif defined(__aarch64__)
    void *x19, *x20, *x21, *x22, *x23, *x24, *x25, *x26, *x27, *x28, *fp, *lr, *sp, *arg;
#else
    ucontext_t uc;
#endif
} FiberCtx;
struct Fiber {
    FiberCtx ctx;
    void *stack;          /* malloc'd stack; NULL until first dispatch */
    ThreadState state;    /* this fiber's private thread state */
    PTask *task;          /* owning task */
    int done;
    struct Fiber *next;     /* event-loop ready queue */
    struct Fiber *waitNext; /* waiter chain inside a PTask */
    struct Fiber *timerNext; /* timer queue (wait() sleeps) */
    struct timespec deadline; /* when this fiber's wait() expires */
};
typedef struct Fiber Fiber;

typedef struct DestroyItem { int kind; void *ptr; } DestroyItem; /* 0 value, 1 env, 2 cell */
/* The destruction cascade almost always holds only a handful of pending
   objects (a single value, an environment plus its cells). Keep a small
   inline buffer so the common release-to-zero path performs no heap
   allocation at all; the buffer grows to the heap only for large cascades
   (freeing a big list/map). `items` points at `inlineItems` until growth. */
#define DESTROY_INLINE_ITEMS 32
typedef struct DestroyWork {
    DestroyItem *items;
    size_t len, cap;
    DestroyItem inlineItems[DESTROY_INLINE_ITEMS];
} DestroyWork;
static void work_init(DestroyWork *w) {
    w->items = w->inlineItems;
    w->len = 0;
    w->cap = DESTROY_INLINE_ITEMS;
}
static void work_dispose(DestroyWork *w) {
    if (w->items && w->items != w->inlineItems) free(w->items);
    w->items = NULL;
    w->len = w->cap = 0;
}

volatile int p_locks_active = 0;

/* Recursive mutexes are (re)created with a recursive attr in p_init,
   before first use (P_LOCK is a no-op until the first spawn sets
   p_locks_active). PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP is glibc-only,
   and winpthreads has no static recursive initializer, so plain static
   initializers + p_init init keeps Linux, macOS and Windows working. */
static pthread_mutex_t valueMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t envMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t printMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t taskMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t extensionMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gcMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t threadMutex = PTHREAD_MUTEX_INITIALIZER;
#define P_LOCK(m) do { if (p_locks_active) pthread_mutex_lock(&(m)); } while (0)
#define P_UNLOCK(m) do { if (p_locks_active) pthread_mutex_unlock(&(m)); } while (0)

/* ---------- globals ---------- */
static PTask *tasks;
static Extension *extensions;
static PEnv *globalEnv;
static int shuttingDown;
static int initRegistered;
static ThreadState *threadStates;
static ThreadState mainThreadState;
static _Thread_local ThreadState *t_state;
static _Thread_local int insideTask;
static int64_t activeTasks; /* tasks submitted but not yet finished */

/* ---------- GC state ---------- */
static PValue *gcValues;
static PEnv *gcEnvs;
static PCell *gcCells;
static int64_t gcAllocSinceCollect;
static int64_t gcTracked; /* live GC-tracked objects; sweep pacing heuristic only */
static int gcCollecting;
static int64_t gcCollections;
static int64_t gcCollectedValues, gcCollectedEnvs, gcCollectedCells;
static inline PValue *ref_or_borrow(PValue *v) {
    if (v && !p_value_is_tagged_int(v) && v->rc >= 0) p_retain(v);
    return v;
}
static inline void ref_or_release(PValue *v) {
    if (v && !p_value_is_tagged_int(v) && v->rc >= 0 && !v->gcGone) p_release(v);
}

static int runtimeProfileEnabled;
static unsigned long long profAllocCalls, profAllocBytes, profRetains, profReleases;
/* Extended profiling counters (gated by PISKRA_PROFILE_RUNTIME): break down
   where time goes — operator dispatch, map hashing, inline-cache reads, string
   work, and GC — so we can localize the piskra-vs-C gap before optimizing. */
static unsigned long long profOpAdd, profOpSub, profOpMul, profOpDiv, profOpMod, profOpNeg;
static unsigned long long profMapFindKey, profMapFindString;
static unsigned long long profHashStrCompute, profHashStrHit;
static unsigned long long profICIndex, profICField;
static unsigned long long profStrConcat, profStrCmp;
static unsigned long long profGcRuns, profGcMarked;
/* Granular call counters: which codegen-facing entry points dominate retains. */
static unsigned long long profCallEnvStore, profCallIcIndex, profCallIcField;
static unsigned long long profCallIndex, profCallIndexInt, profCallIndexStr, profCallField;
static unsigned long long profCallIndexSet, profCallIndexSetInt, profCallIndexSetStr, profCallConcat;
static unsigned long long profRetainsReal, profReleasesReal;
static void profile_add(unsigned long long *counter, unsigned long long value) {
    if (runtimeProfileEnabled) __atomic_add_fetch(counter, value, __ATOMIC_RELAXED);
}

/* ---------- allocation helpers ---------- */
static void *xmalloc(size_t n) {
    profile_add(&profAllocCalls, 1); profile_add(&profAllocBytes, n ? n : 1);
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "piskra: Memory: out of memory\n"); fflush(stderr); _exit(1); }
    return p;
}
static void *xcalloc(size_t n, size_t sz) {
    size_t count = n ? n : 1, size = sz ? sz : 1;
    profile_add(&profAllocCalls, 1); profile_add(&profAllocBytes, (unsigned long long)count * size);
    void *p = calloc(count, size);
    if (!p) { fprintf(stderr, "piskra: Memory: out of memory\n"); fflush(stderr); _exit(1); }
    return p;
}
static void *xrealloc(void *p, size_t n) {
    profile_add(&profAllocCalls, 1); profile_add(&profAllocBytes, n ? n : 1);
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "piskra: Memory: out of memory\n"); fflush(stdout); _exit(1); }
    return q;
}
static char *copy_cstr(const char *s) {
    size_t n = strlen(s);
    char *r = (char *)xmalloc(n + 1);
    memcpy(r, s, n + 1);
    return r;
}
static int value_is_gc(PValue *v) {
    if (!v) return 0;
    switch (tagof(v)) {
        case V_LIST: case V_MAP: case V_FUNCTION: case V_TASK: case V_REF: case V_MODULE: return 1;
        default: return 0;
    }
}

/* forward declarations */
static void release_env_impl(PEnv *env);
static void release_cell_impl(PCell *cell);
static PEnv *retain_env(PEnv *env);
static PCell *retain_cell(PCell *cell);
static void gc_maybe(void);
static void gc_collect(int all);
static PValue *own(PValue *v);
static PValue *env_get_borrowed(PEnv *env, const char *name);
/* Metatable hooks (implementation in the metatables section below): */
struct PMeta {
    PValue *hooks[P_META_COUNT];
    int inString; /* reentrancy guard for the onString hook */
};
static PValue *meta_hook_of(PValue *v, int hook);
static PValue *meta_invoke(PValue *hook, PValue **argv, int64_t argc);
static PValue *meta_string_or_null(PValue *v);
static PValue *meta_invoke_guarded(PValue *map, int hook, PValue **argv, int64_t argc);
static int meta_registrar_id(const char *name);
static PValue *meta_make_registrar(PValue *map, int hook);
static int meta_has_write_hooks(PValue *v);
static void meta_map_set(PValue *c, PValue *key, PValue *value);
static PValue *map_delete_entry(PValue *m, PValue *key);
static PValue *cell_get_borrowed(PCell *cell);
static void map_set_value(PValue *m, PValue *key, PValue *value);
static void raise_value_owned(PValue *error);
static void raise_error(int64_t type, const char *message);
static void check_not_frozen(PValue *v);
static void string_append_raw(PValue *s, const char *data, int64_t len);
static int64_t string_size(PValue *v);
static const char *string_data(PValue *v);
static PValue *raw_int(long long n);
static PValue *raw_string_len(const char *s, int64_t len);
static PValue *raw_string(const char *s);
static PValue *raw_list(void);
static PValue *raw_map(void);
static PValue *raw_function(PFunction fn, PEnv *env, const char *referenceFlags, int64_t paramCount, int64_t kind);
static PValue *module_get_fresh(PValue *c, const char *key);
static PValue *module_find_borrowed(PValue *c, const char *key);
static void module_set(PValue *c, const char *key, PValue *value);
static PValue *module_no_export(PValue *c, const char *key);
static const char *module_display_name(PValue *v);
typedef struct ModuleEntry ModuleEntry;
struct ModuleEntry {
    char *key;
    char *display;
    PFunction initFn;
    char *exportsCsv;
    int isNative;
    int isShared;
    char *sharedPath;
    char *sharedSymbol;
    void *sharedHandle;
    int state; /* 0 = new, 1 = loading, 2 = loaded */
    PEnv *moduleEnv;
    PEnv *exportsEnv;
    PValue *value;
    PValue *initResult;
    ModuleEntry *next;
};
static ModuleEntry *moduleList;
static pthread_mutex_t moduleMutex = PTHREAD_MUTEX_INITIALIZER; /* serializes module_load */
typedef struct CopyMemo CopyMemo;
struct PStringBuilder;
extern void p_string_builder_free(struct PStringBuilder *b);
static PValue *copy_impl(PValue *value, CopyMemo *memo);
static PValue *index_fresh(PValue *c, PValue *key);
static PValue *list_get_fresh(PValue *l, long long i);
static void list_promote(PValue *list);
static long long list_load_int(PValue *list, size_t idx);
static double list_load_float(PValue *list, size_t idx);
static void list_remove_at(PValue *l, long long index);
static Entry *map_find_key(PValue *m, PValue *key);
static Entry *map_find_string(PValue *m, const char *key);
static void map_set_string(PValue *m, const char *key, PValue *value);
static long long env_visible_count(PEnv *env);
static EnvEntry *env_visible_entry(PEnv *env, long long index);
static void env_store(PEnv *env, const char *name, PValue *value, int defineLocal, int staticKey);
static PValue *iter_key_fresh(PValue *v, long long i);
static PValue *iter_value_fresh(PValue *v, long long i);
static PValue *field_fresh(PValue *c, const char *key);
static PValue *copy_entry(PValue *value);
static void list_add_impl(PValue *list, PValue *value);
static PValue *raw_string(const char *s);
static PValue *raw_int(long long n);
static double number(PValue *v);
static long long integer(PValue *v);
static PValue *make_error_map_owned(PValue *message, PValue *type);
static void raise_value_owned(PValue *error);
static int pvalue_order(PValue *a, PValue *b);
static void psort_values(PValue **a, int64_t n);
static void psort_longs(long long *a, int64_t n);
static void join_task(PTask *task);
static void reset_flow(void);
static int call_guarded(PValue *fn, int64_t argc, PValue **argv, PValue **outResult, PValue **outError);
static PValue *to_string_fresh(PValue *v);
static PValue *add_impl(PValue *a, PValue *b);
static PValue *concat_impl(PValue *a, PValue *b);
static PValue *string_from_range(const char *s, size_t len);
static int equal(PValue *a, PValue *b);
static long long list_load_int(PValue *list, size_t idx);
static void list_add_impl(PValue *list, PValue *value);

/* ---------- thread state / resource stack ---------- */
static ThreadState *thread_state(void) {
    if (t_state) return t_state;
    ThreadState *st = &mainThreadState;
    memset(st, 0, sizeof(*st));
    t_state = st;
    pthread_mutex_lock(&threadMutex);
    st->next = threadStates;
    threadStates = st;
    pthread_mutex_unlock(&threadMutex);
    return st;
}
static void thread_state_register_worker(ThreadState *st) {
    memset(st, 0, sizeof(*st));
    t_state = st;
    pthread_mutex_lock(&threadMutex);
    st->next = threadStates;
    threadStates = st;
    pthread_mutex_unlock(&threadMutex);
}
static void pools_drain(void); /* defined with the object pools below */
static void thread_state_unregister(ThreadState *st) {
    pools_drain(); /* worker-local pooled objects die with the thread */
    pthread_mutex_lock(&threadMutex);
    ThreadState **link = &threadStates;
    while (*link && *link != st) link = &(*link)->next;
    if (*link) *link = st->next;
    pthread_mutex_unlock(&threadMutex);
    free(st->entries);
    st->entries = NULL; st->len = st->cap = 0;
    t_state = NULL;
}
static void res_push(ThreadState *st, int kind, void *ptr) {
    if (st->len == st->cap) {
        st->cap = st->cap ? st->cap * 2 : 64;
        st->entries = (ResEntry *)xrealloc(st->entries, st->cap * sizeof(ResEntry));
    }
    st->entries[st->len].kind = kind;
    st->entries[st->len].ptr = ptr;
    st->len++;
}
int64_t p_mark(void) { return (int64_t)thread_state()->len; }
void p_push_value(PValue *value) {
    if (!value || p_value_is_tagged_int(value) || value->rc < 0) return;
    res_push(thread_state(), RES_VALUE, value);
}
void p_push_env(PEnv *env) {
    if (!env) return;
    res_push(thread_state(), RES_ENV, env);
}
/* Register an owned value/pointer for scope-based cleanup. */
static PValue *own(PValue *v) { p_push_value(v); return v; }
/* Retain a borrowed value and register it (used by the compiler's inline
   cache fast path when the cached value is not an immortal singleton). */
PValue *p_own_borrowed(PValue *v) {
    if (!v || p_value_is_tagged_int(v) || v->rc < 0) return v;
    ref_or_borrow(v);
    res_push(thread_state(), RES_VALUE, v);
    return v;
}
static void pop_to(int64_t mark, int allowGC) {
    ThreadState *st = thread_state();
    if (mark < 0) mark = 0;
    if ((size_t)mark > st->len) mark = (int64_t)st->len;
    int saved = st->gcDisabled;
    st->gcDisabled++;
    while (st->len > (size_t)mark) {
        ResEntry e = st->entries[--st->len];
        switch (e.kind) {
            case RES_VALUE: ref_or_release((PValue *)e.ptr); break;
            case RES_ENV: release_env_impl((PEnv *)e.ptr); break;
            case RES_CELL: release_cell_impl((PCell *)e.ptr); break;
            case RES_BUILDER: p_string_builder_free((PStringBuilder *)e.ptr); break;
            case RES_FREE: free(e.ptr); break;
        }
    }
    st->gcDisabled = saved;
    if (allowGC && st->gcDisabled == 0) gc_maybe();
}
void p_pop(int64_t mark) { pop_to(mark, 1); }

/* ---------- GC bookkeeping ---------- */
static void gc_link_value(PValue *v) {
    if (!value_is_gc(v)) return;
    P_LOCK(gcMutex);
    v->gcTracked = 1;
    v->gcPrev = NULL;
    v->gcNext = gcValues;
    if (gcValues) gcValues->gcPrev = v;
    gcValues = v;
    gcTracked++;
    gcAllocSinceCollect++;
    P_UNLOCK(gcMutex);
}
static void gc_unlink_value(PValue *v) {
    if (!v->gcTracked) return;
    P_LOCK(gcMutex);
    if (v->gcPrev) v->gcPrev->gcNext = v->gcNext;
    else if (gcValues == v) gcValues = v->gcNext;
    if (v->gcNext) v->gcNext->gcPrev = v->gcPrev;
    v->gcPrev = v->gcNext = NULL;
    v->gcTracked = 0;
    gcTracked--;
    P_UNLOCK(gcMutex);
}
static void gc_link_env(PEnv *e) {
    P_LOCK(gcMutex);
    e->gcTracked = 1;
    e->gcPrev = NULL;
    e->gcNext = gcEnvs;
    if (gcEnvs) gcEnvs->gcPrev = e;
    gcEnvs = e;
    gcTracked++;
    gcAllocSinceCollect++;
    P_UNLOCK(gcMutex);
}
static void gc_unlink_env(PEnv *e) {
    if (!e->gcTracked) return;
    P_LOCK(gcMutex);
    if (e->gcPrev) e->gcPrev->gcNext = e->gcNext;
    else if (gcEnvs == e) gcEnvs = e->gcNext;
    if (e->gcNext) e->gcNext->gcPrev = e->gcPrev;
    e->gcPrev = e->gcNext = NULL;
    e->gcTracked = 0;
    gcTracked--;
    P_UNLOCK(gcMutex);
}
static void gc_link_cell(PCell *c) {
    P_LOCK(gcMutex);
    c->gcTracked = 1;
    c->gcPrev = NULL;
    c->gcNext = gcCells;
    if (gcCells) gcCells->gcPrev = c;
    gcCells = c;
    gcTracked++;
    gcAllocSinceCollect++;
    P_UNLOCK(gcMutex);
}
static void gc_unlink_cell(PCell *c) {
    if (!c->gcTracked) return;
    P_LOCK(gcMutex);
    if (c->gcPrev) c->gcPrev->gcNext = c->gcNext;
    else if (gcCells == c) gcCells = c->gcNext;
    if (c->gcNext) c->gcNext->gcPrev = c->gcPrev;
    c->gcPrev = c->gcNext = NULL;
    c->gcTracked = 0;
    gcTracked--;
    P_UNLOCK(gcMutex);
}

/* ---------- fixed-size object pools (slabs) ----------
   Frame churn (a PEnv plus binding cells/entries per call, a boxed PValue
   per arithmetic result, an Entry per map insertion) otherwise pays a
   malloc/free pair for every short-lived object. Objects are carved from
   32 KiB slabs (one header + fixed-size slots) on the thread that needs
   them and recycled through thread-local freelists, zeroed on return,
   re-linked/populated exactly like fresh calloc memory on reuse. A slab
   is released wholesale when every slot is back on its owner thread's
   freelist; frees by other threads go to the slab's atomic return stack
   and are drained by the owner. Slabs still live at thread exit move to
   a global orphan list freed at shutdown. Pool links reuse the gcNext
   (values/envs/cells) or next (entries) field, dead once unlinked. */
/* Slab allocations need 32 KiB alignment; posix_memalign is unavailable
   in the Windows CRT, where _aligned_malloc/_aligned_free are used. */
static void *piskra_aligned_alloc(size_t alignment, size_t size) {
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#else
    void *p = NULL;
    if (posix_memalign(&p, alignment, size) != 0) return NULL;
    return p;
#endif
}
static void piskra_aligned_free(void *p) {
#if defined(_WIN32)
    _aligned_free(p);
#else
    free(p);
#endif
}
typedef struct SlabHdr {
    int64_t onFree;               /* slots currently on the owner's freelist */
    void *owner;               /* owning ThreadState*, NULL once orphaned */
    void *retHead;             /* atomic return stack for foreign frees */
    struct SlabHdr *next;      /* owner registry / orphan list link */
} SlabHdr;
#define SLAB_BYTES 32768
static pthread_mutex_t slabOrphanMutex = PTHREAD_MUTEX_INITIALIZER;
#define SLAB_OF(ptr) ((SlabHdr *)((uintptr_t)(ptr) & ~(uintptr_t)(SLAB_BYTES - 1)))
#define DEFINE_SLAB_POOL(TYPE, LINK, SING, PLUR, POISON) \
    static _Thread_local TYPE *pool##PLUR; \
    static _Thread_local int64_t pool##PLUR##N; \
    static _Thread_local SlabHdr *slab##PLUR; \
    static SlabHdr *orphan##PLUR; \
    enum { SLAB_SLOTS_##PLUR = (SLAB_BYTES - (int)sizeof(SlabHdr)) / (int)sizeof(TYPE) }; \
    static void slab_release_##PLUR(SlabHdr *h) { \
        TYPE **link = &pool##PLUR; \
        while (*link) { \
            TYPE *cur = *link; \
            if ((uintptr_t)cur >= (uintptr_t)h && (uintptr_t)cur < (uintptr_t)h + SLAB_BYTES) { *link = cur->LINK; pool##PLUR##N--; } \
            else link = &cur->LINK; \
        } \
        SlabHdr **reg = &slab##PLUR; \
        while (*reg && *reg != h) reg = &(*reg)->next; \
        if (*reg) *reg = h->next; \
        piskra_aligned_free(h); \
    } \
    static int slab_drain_##PLUR(SlabHdr *h) { \
        TYPE *chain = (TYPE *)__atomic_exchange_n((TYPE **)&h->retHead, NULL, __ATOMIC_ACQ_REL); \
        if (!chain) return 0; \
        int64_t n = 0; \
        TYPE *tail = chain; \
        for (TYPE *c = chain; c; c = c->LINK) { n++; tail = c; } \
        h->onFree += n; \
        if (h->onFree >= SLAB_SLOTS_##PLUR) { slab_release_##PLUR(h); return 1; } \
        tail->LINK = pool##PLUR; \
        pool##PLUR = chain; \
        pool##PLUR##N += n; \
        return 0; \
    } \
    static TYPE *pool_get_##SING(void) { \
        TYPE *v = pool##PLUR; \
        if (!v) { \
            for (SlabHdr *h = slab##PLUR; h && !v;) { SlabHdr *next = h->next; slab_drain_##PLUR(h); h = next; } \
            v = pool##PLUR; \
        } \
        if (!v) { \
            void *base = NULL; \
            base = piskra_aligned_alloc(SLAB_BYTES, SLAB_BYTES); \
            if (!base) { \
                fprintf(stderr, "piskra: Memory: out of memory\n"); fflush(stderr); _exit(1); \
            } \
            memset(base, 0, SLAB_BYTES); \
            SlabHdr *h = (SlabHdr *)base; \
            h->onFree = 0; \
            h->owner = thread_state(); \
            h->retHead = NULL; \
            h->next = slab##PLUR; \
            slab##PLUR = h; \
            TYPE *objs = (TYPE *)((char *)base + sizeof(SlabHdr)); \
            for (int64_t i = 0; i < SLAB_SLOTS_##PLUR; i++) { objs[i].LINK = pool##PLUR; pool##PLUR = &objs[i]; pool##PLUR##N++; } \
            profile_add(&profAllocCalls, 1); profile_add(&profAllocBytes, SLAB_BYTES); \
            v = pool##PLUR; \
        } \
        pool##PLUR = v->LINK; \
        pool##PLUR##N--; \
        SLAB_OF(v)->onFree--; \
        return v; \
    } \
    static void pool_put_##SING(TYPE *v) { \
        SlabHdr *h = SLAB_OF(v); \
        memset(v, 0, sizeof(TYPE)); \
        POISON; \
        if (h->owner != thread_state()) { \
            TYPE *head; \
            do { head = (TYPE *)h->retHead; v->LINK = head; } \
            while (!__atomic_compare_exchange_n((TYPE **)&h->retHead, &head, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)); \
            return; \
        } \
        v->LINK = pool##PLUR; \
        pool##PLUR = v; \
        pool##PLUR##N++; \
        if (++h->onFree >= SLAB_SLOTS_##PLUR) slab_release_##PLUR(h); \
    } \
    static void pool_drain_##PLUR(void) { \
        pool##PLUR = NULL; \
        pool##PLUR##N = 0; \
        SlabHdr *h = slab##PLUR; \
        slab##PLUR = NULL; \
        while (h) { \
            SlabHdr *next = h->next; \
            if (!slab_drain_##PLUR(h)) { \
                h->owner = NULL; \
                pthread_mutex_lock(&slabOrphanMutex); \
                h->next = orphan##PLUR; \
                orphan##PLUR = h; \
                pthread_mutex_unlock(&slabOrphanMutex); \
            } \
            h = next; \
        } \
    } \
    static void slab_free_orphans_##PLUR(void) { \
        SlabHdr *h = orphan##PLUR; \
        orphan##PLUR = NULL; \
        while (h) { SlabHdr *next = h->next; piskra_aligned_free(h); h = next; } \
    }
DEFINE_SLAB_POOL(PValue, gcNext, value, Values, v->rc = -999)
DEFINE_SLAB_POOL(PEnv, gcNext, env, Envs, v->rc = -999)
DEFINE_SLAB_POOL(PCell, gcNext, cell, Cells, v->rc = -999)
DEFINE_SLAB_POOL(EnvEntry, next, entry, Entries, (void)0)
DEFINE_SLAB_POOL(Entry, next, mapentry, MapEntries, (void)0)
static void pools_drain(void) {
    pool_drain_Values();
    pool_drain_Envs();
    pool_drain_Cells();
    pool_drain_Entries();
    pool_drain_MapEntries();
}
static void slabs_free_orphans(void) {
    slab_free_orphans_Values();
    slab_free_orphans_Envs();
    slab_free_orphans_Cells();
    slab_free_orphans_Entries();
    slab_free_orphans_MapEntries();
}

static PValue *new_value(VTag tag) {
    PValue *v = pool_get_value();
    v->tag = tag;
    v->rc = 1;
    gc_link_value(v);
    return v;
}
PValue *p_retain(PValue *value) {
    profile_add(&profRetains, 1);
    if (!value || p_value_is_tagged_int(value) || value->rc < 0) return value;
    profile_add(&profRetainsReal, 1);
    if (p_locks_active) __atomic_add_fetch(&value->rc, 1, __ATOMIC_RELAXED);
    else value->rc++;
    return value;
}
static PEnv *retain_env(PEnv *env) {
    if (!env || env->rc < 0) return env;
    if (p_locks_active) __atomic_add_fetch(&env->rc, 1, __ATOMIC_RELAXED);
    else env->rc++;
    return env;
}
static PCell *retain_cell(PCell *cell) {
    if (!cell || cell->rc < 0) return cell;
    if (p_locks_active) __atomic_add_fetch(&cell->rc, 1, __ATOMIC_RELAXED);
    else cell->rc++;
    return cell;
}

static void work_push(DestroyWork *w, int kind, void *ptr) {
    if (w->len == w->cap) {
        size_t newCap = w->cap ? w->cap * 2 : DESTROY_INLINE_ITEMS;
        if (w->items == w->inlineItems) {
            DestroyItem *grown = (DestroyItem *)xmalloc(newCap * sizeof(DestroyItem));
            if (w->len) memcpy(grown, w->items, w->len * sizeof(DestroyItem));
            w->items = grown;
        } else {
            w->items = (DestroyItem *)xrealloc(w->items, newCap * sizeof(DestroyItem));
        }
        w->cap = newCap;
    }
    w->items[w->len].kind = kind;
    w->items[w->len].ptr = ptr;
    w->len++;
}
static void release_value_into(PValue *v, DestroyWork *w) {
    if (!v || p_value_is_tagged_int(v) || v->rc < 0 || v->gcGone) return;
    int64_t old;
    if (p_locks_active) old = __atomic_sub_fetch(&v->rc, 1, __ATOMIC_ACQ_REL);
    else old = --v->rc;
    if (old == 0) work_push(w, 0, v);
    else if (old < 0) { fprintf(stderr, "piskra: Memory: reference count underflow\n"); abort(); }
}
static void release_env_into(PEnv *env, DestroyWork *w) {
    if (!env || env->rc < 0 || env->gcGone) return;
    int64_t old;
    if (p_locks_active) old = __atomic_sub_fetch(&env->rc, 1, __ATOMIC_ACQ_REL);
    else old = --env->rc;
    if (old == 0) work_push(w, 1, env);
    else if (old < 0) { fprintf(stderr, "piskra: Memory: environment reference underflow\n"); abort(); }
}
static void release_cell_into(PCell *cell, DestroyWork *w) {
    if (!cell || cell->rc < 0 || cell->gcGone) return;
    int64_t old;
    if (p_locks_active) old = __atomic_sub_fetch(&cell->rc, 1, __ATOMIC_ACQ_REL);
    else old = --cell->rc;
    if (old == 0) work_push(w, 2, cell);
    else if (old < 0) { fprintf(stderr, "piskra: Memory: cell reference underflow\n"); abort(); }
}

static void free_value_payload(PValue *v, DestroyWork *w) {
    if (v->meta) {
        for (int i = 0; i < P_META_COUNT; i++)
            if (v->meta->hooks[i]) release_value_into(v->meta->hooks[i], w);
        free(v->meta);
        v->meta = NULL;
    }
    switch (tagof(v)) {
        case V_STRING:
            if (v->as.string.data != v->as.string.small) free(v->as.string.data);
            break;
        case V_LIST:
            if (v->as.list.storageKind) {
                free(v->as.list.intItems);
            } else {
                for (size_t i = 0; i < v->as.list.len; i++)
                    release_value_into(v->as.list.items[i], w);
                free(v->as.list.items);
            }
            break;
        case V_MAP: {
            Entry *e = v->as.map.first;
            while (e) {
                Entry *next = e->next;
                release_value_into(e->keyValue, w);
                release_value_into(e->value, w);
                pool_put_mapentry(e);
                e = next;
            }
            free(v->mapBuckets);
            v->mapBuckets = NULL;
            v->mapBucketCount = 0;
            if (v->as.map.viewEnv) release_env_into(v->as.map.viewEnv, w);
            break;
        }
        case V_FUNCTION:
            release_env_into(v->as.function.env, w);
            break;
        case V_MODULE:
            release_env_into(v->as.module.exports, w);
            break;
        case V_REF:
            release_cell_into(v->as.reference.cell, w);
            break;
        default: break;
    }
}
static void free_env_payload(PEnv *env, DestroyWork *w) {
    EnvEntry *e = (EnvEntry *)env->first;
    while (e) {
        EnvEntry *next = e->next;
        if (e->ownsKey) free(e->key);
        release_cell_into(e->cell, w);
        pool_put_entry(e);
        e = next;
    }
    release_env_into(env->parent, w);
}
static void free_cell_payload(PCell *cell, DestroyWork *w) {
    free(cell->initName);
    cell->initName = NULL;
    cell->initPending = 0;
    release_value_into(cell->value, w);
}
static void process_destroy_work(DestroyWork *w) {
    while (w->len) {
        DestroyItem item = w->items[--w->len];
        if (item.kind == 0) {
            PValue *v = (PValue *)item.ptr;
            gc_unlink_value(v);
            free_value_payload(v, w);
            pool_put_value(v);
        } else if (item.kind == 1) {
            PEnv *env = (PEnv *)item.ptr;
            gc_unlink_env(env);
            free_env_payload(env, w);
            pool_put_env(env);
        } else {
            PCell *cell = (PCell *)item.ptr;
            gc_unlink_cell(cell);
            free_cell_payload(cell, w);
            pool_put_cell(cell);
        }
    }
}
void p_release(PValue *value) {
    profile_add(&profReleases, 1);
    if (!value || p_value_is_tagged_int(value) || value->rc < 0 || value->gcGone) return;
    profile_add(&profReleasesReal, 1);
    int64_t old;
    if (p_locks_active) old = __atomic_sub_fetch(&value->rc, 1, __ATOMIC_ACQ_REL);
    else old = --value->rc;
    if (old != 0) {
        if (old < 0) { fprintf(stderr, "piskra: Memory: reference count underflow\n"); abort(); }
        return;
    }
    DestroyWork w; work_init(&w);
    work_push(&w, 0, value);
    process_destroy_work(&w);
    work_dispose(&w);
}

static void release_env_impl(PEnv *env) {
    if (!env || env->rc < 0 || env->gcGone) return;
    int64_t old;
    if (p_locks_active) old = __atomic_sub_fetch(&env->rc, 1, __ATOMIC_ACQ_REL);
    else old = --env->rc;
    if (old != 0) {
        if (old < 0) { fprintf(stderr, "piskra: Memory: environment reference underflow\n"); abort(); }
        return;
    }
    DestroyWork w; work_init(&w);
    work_push(&w, 1, env);
    process_destroy_work(&w);
    work_dispose(&w);
}
static void release_cell_impl(PCell *cell) {
    if (!cell || cell->rc < 0 || cell->gcGone) return;
    int64_t old;
    if (p_locks_active) old = __atomic_sub_fetch(&cell->rc, 1, __ATOMIC_ACQ_REL);
    else old = --cell->rc;
    if (old != 0) {
        if (old < 0) { fprintf(stderr, "piskra: Memory: cell reference underflow\n"); abort(); }
        return;
    }
    DestroyWork w; work_init(&w);
    work_push(&w, 2, cell);
    process_destroy_work(&w);
    work_dispose(&w);
}

/* ============================ cells ============================ */
static PCell *make_cell_untracked(void) {
    PCell *c = pool_get_cell();
    c->rc = 1;
    c->value = p_nil();
    gc_link_cell(c);
    return c;
}
PCell *p_cell_new(void) {
    PCell *c = make_cell_untracked();
    res_push(thread_state(), RES_CELL, c);
    return c;
}
static PValue *cell_get_borrowed(PCell *cell) {
    if (!cell) return p_nil();
    if (cell->initPending) {
        char buf[1024];
        snprintf(buf, sizeof buf, "binding '%s' accessed before initialization (cyclic import)",
                 cell->initName ? cell->initName : "?");
        raise_error(P_ERR_TYPE, buf);
    }
    return cell->value ? cell->value : p_nil();
}
PValue *p_cell_get(PCell *cell) { return own(ref_or_borrow(cell_get_borrowed(cell))); }
void p_cell_set(PCell *cell, PValue *value) {
    if (!cell) return;
    if (cell->initPending) { cell->initPending = 0; free(cell->initName); cell->initName = NULL; }
    value = value ? value : p_nil();
    if (tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    value = value ? value : p_nil();
    PValue *old = cell->value;
    cell->value = ref_or_borrow(value);
    if (old) ref_or_release(old);
}

/* ============================ environments ============================ */
static EnvEntry *env_find_any(PEnv *env, const char *name) {
    for (PEnv *e = env; e; e = e->parent) {
        for (EnvEntry *item = (EnvEntry *)e->first; item; item = item->next)
            if (item->key == name || !strcmp(item->key, name)) return item;
    }
    return NULL;
}
static EnvEntry *env_find_local(PEnv *env, const char *name) {
    if (!env) return NULL;
    for (EnvEntry *item = (EnvEntry *)env->first; item; item = item->next)
        if (item->key == name || !strcmp(item->key, name)) return item;
    return NULL;
}
static EnvEntry *env_add(PEnv *env, const char *name, int ownsKey, PCell *cell) {
    EnvEntry *e = pool_get_entry();
    e->key = ownsKey ? copy_cstr(name) : (char *)name;
    e->ownsKey = ownsKey;
    e->cell = cell;
    e->next = (EnvEntry *)env->first;
    env->first = e;
    return e;
}
PEnv *p_env_root(PEnv *env) {
    while (env && env->parent) env = env->parent;
    return env;
}
PEnv *p_env_new(PEnv *parent) {
    PEnv *env = pool_get_env();
    env->rc = 1;
    env->parent = retain_env(parent);
    gc_link_env(env);
    res_push(thread_state(), RES_ENV, env); /* registered: released at scope pop */
    return env;
}
void p_env_reset_iteration(PEnv *env, const char *keepFirst, const char *keepSecond) {
    if (!env) return;
    P_LOCK(envMutex);
    EnvEntry **link = (EnvEntry **)&env->first;
    while (*link) {
        EnvEntry *item = *link;
        int keep = (keepFirst && !strcmp(item->key, keepFirst)) ||
                   (keepSecond && !strcmp(item->key, keepSecond));
        if (keep) { link = &item->next; continue; }
        *link = item->next;
        if (item->ownsKey) free(item->key);
        release_cell_impl(item->cell);
        pool_put_entry(item);
    }
    P_UNLOCK(envMutex);
}
static PValue *env_bind_iter_impl(PEnv *env, PValue *sequence, long long index, const char *first,
                                   const char *second, int64_t pair) {
    if (!env) return p_nil();
    PValue *firstValue = NULL, *secondValue = NULL;
    if (first && first[0]) {
        firstValue = pair ? iter_key_fresh(sequence, index)
                          : iter_value_fresh(sequence, index);
    }
    if (second && second[0]) secondValue = iter_value_fresh(sequence, index);
    P_LOCK(envMutex);
    EnvEntry **link = (EnvEntry **)&env->first;
    while (*link) {
        EnvEntry *item = *link;
        int keep = (first && first[0] && !strcmp(item->key, first)) ||
                   (second && second[0] && !strcmp(item->key, second));
        if (keep) { link = &item->next; continue; }
        *link = item->next;
        if (item->ownsKey) free(item->key);
        release_cell_impl(item->cell);
        pool_put_entry(item);
    }
    const char *names[2] = { first, second };
    PValue *values[2] = { firstValue, secondValue };
    for (int i = 0; i < 2; i++) {
        if (!names[i] || !names[i][0]) continue;
        EnvEntry *item = env_find_local(env, names[i]);
        if (item) p_cell_set(item->cell, values[i] ? values[i] : p_nil());
        else {
            PCell *cell = make_cell_untracked();
            p_cell_set(cell, values[i] ? values[i] : p_nil());
            env_add(env, names[i], 0, cell);
        }
    }
    P_UNLOCK(envMutex);
    if (firstValue) ref_or_release(firstValue);
    if (secondValue) ref_or_release(secondValue);
    return firstValue ? firstValue : p_nil(); /* cell now owns the value */
}
void p_env_bind_iter(PEnv *env, PValue *sequence, long long index, const char *first,
                     const char *second, int64_t pair) {
    env_bind_iter_impl(env, sequence, index, first, second, pair);
}
PValue *p_env_bind_iter_value(PEnv *env, PValue *sequence, long long index, const char *name) {
    return env_bind_iter_impl(env, sequence, index, name, NULL, 0);
}
static void env_store(PEnv *env, const char *name, PValue *value, int defineLocal, int staticKey) {

    profile_add(&profCallEnvStore, 1);    if (!env) return;
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    P_LOCK(envMutex);
    EnvEntry *item = defineLocal ? env_find_local(env, name) : env_find_any(env, name);
    if (!item) {
        PCell *cell = make_cell_untracked();
        p_cell_set(cell, value);
        env_add(env, name, !staticKey, cell);
        P_UNLOCK(envMutex);
        return;
    }
    P_LOCK(valueMutex);
    p_cell_set(item->cell, value);
    P_UNLOCK(valueMutex);
    P_UNLOCK(envMutex);
}
void p_env_set(PEnv *env, const char *name, PValue *value) { env_store(env, name, value, 0, 0); }
void p_env_set_static(PEnv *env, const char *name, PValue *value) { env_store(env, name, value, 0, 1); }
void p_env_define(PEnv *env, const char *name, PValue *value) { env_store(env, name, value, 1, 0); }
void p_env_define_static(PEnv *env, const char *name, PValue *value) { env_store(env, name, value, 1, 1); }

/* `name += value`: operators produce a fresh value, so this rebinds the
   variable; objects already aliased elsewhere keep their old contents. */
void p_env_add_assign_static(PEnv *env, const char *name, PValue *value) {
    if (!env) return;
    P_LOCK(envMutex);
    EnvEntry *item = env_find_any(env, name);
    if (!item) {
        PCell *cell = make_cell_untracked();
        p_cell_set(cell, p_nil());
        env_add(env, name, 0, cell);
        item = (EnvEntry *)env->first;
    }
    PValue *old = cell_get_borrowed(item->cell);
    PValue *rhs = value && tagof(value) == V_REF ? cell_get_borrowed(value->as.reference.cell) : value;
    PValue *result = add_impl(old, rhs);
    p_cell_set(item->cell, result);
    ref_or_release(result);
    P_UNLOCK(envMutex);
}

static PValue *env_get_borrowed(PEnv *env, const char *name) {
    if (!env) return p_nil();
    P_LOCK(envMutex);
    EnvEntry *item = env_find_any(env, name);
    PValue *v = item ? cell_get_borrowed(item->cell) : p_nil();
    P_UNLOCK(envMutex);
    return v ? v : p_nil();
}
PValue *p_env_get(PEnv *env, const char *name) {
    return own(ref_or_borrow(env_get_borrowed(env, name)));
}
PValue *p_deref(PValue *value) {
    if (!value) return p_nil();
    if (p_value_is_tagged_int(value)) return value;
    if (tagof(value) == V_REF) return cell_get_borrowed(value->as.reference.cell);
    return value;
}
PValue *p_ref(PEnv *env, const char *name) {
    PValue *ref = new_value(V_REF);
    P_LOCK(envMutex);
    EnvEntry *item = env_find_any(env, name);
    if (item) {
        ref->as.reference.cell = retain_cell(item->cell);
    } else {
        ref->as.reference.cell = make_cell_untracked();
        p_cell_set(ref->as.reference.cell, env_get_borrowed(env, name));
    }
    P_UNLOCK(envMutex);
    return own(ref);
}
PValue *p_ref_value(PValue *value) {
    PValue *ref = new_value(V_REF);
    PCell *cell = make_cell_untracked();
    p_cell_set(cell, value);
    ref->as.reference.cell = cell;
    return own(ref);
}
PValue *p_ref_cell(PCell *cell) {
    PValue *ref = new_value(V_REF);
    ref->as.reference.cell = retain_cell(cell);
    return own(ref);
}
static void env_define_param_impl(PEnv *env, const char *name, PValue *value, int64_t byReference, int staticKey) {
    if (!env) return;
    P_LOCK(envMutex);
    EnvEntry *item = env_find_local(env, name);
    if (byReference) {
        if (!value || tagof(value) != V_REF) {
            P_UNLOCK(envMutex);
            raise_error(P_ERR_TYPE, "reference parameter requires a variable argument");
            return;
        }
        PCell *cell = retain_cell(value->as.reference.cell);
        if (item) { if (item->cell) release_cell_impl(item->cell); item->cell = cell; }
        else env_add(env, name, !staticKey, cell);
    } else {
        if (!item) {
            PCell *cell = make_cell_untracked();
            p_cell_set(cell, value);
            env_add(env, name, !staticKey, cell);
        } else {
            p_cell_set(item->cell, value);
        }
    }
    P_UNLOCK(envMutex);
}
void p_env_define_param(PEnv *env, const char *name, PValue *value, int64_t byReference) {
    env_define_param_impl(env, name, value, byReference, 0);
}
void p_env_define_param_static(PEnv *env, const char *name, PValue *value, int64_t byReference) {
    env_define_param_impl(env, name, value, byReference, 1);
}
/* Extension-method receiver rebinding: write back through the cell so that
   `self = newValue` inside an extension updates the caller's variable. */
void p_extend_receiver(PEnv *env, const char *name, PValue *value) {
    if (!env) return;
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    P_LOCK(envMutex);
    EnvEntry *item = env_find_local(env, name);
    if (item && item->cell) p_cell_set(item->cell, value);
    P_UNLOCK(envMutex);
}
static long long env_visible_count(PEnv *env) {
    long long count = 0;
    for (PEnv *scope = env; scope; scope = scope->parent)
        for (EnvEntry *item = (EnvEntry *)scope->first; item; item = item->next) {
            int shadowed = 0;
            for (PEnv *scopeEnv = env; scopeEnv != scope; scopeEnv = scopeEnv->parent)
                if (env_find_local(scopeEnv, item->key)) { shadowed = 1; break; }
            if (!shadowed) count++;
        }
    return count;
}
static EnvEntry *env_visible_entry(PEnv *env, long long index) {
    for (PEnv *scope = env; scope; scope = scope->parent)
        for (EnvEntry *item = (EnvEntry *)scope->first; item; item = item->next) {
            int shadowed = 0;
            for (PEnv *scopeEnv = env; scopeEnv != scope; scopeEnv = scopeEnv->parent)
                if (env_find_local(scopeEnv, item->key)) { shadowed = 1; break; }
            if (!shadowed && index-- == 0) return item;
        }
    return NULL;
}
PValue *p_globals(PEnv *env) {
    PValue *v = raw_map();
    v->as.map.viewEnv = retain_env(env);
    return own(v);
}

/* ============================ constructors ============================ */
static PValue nilSingleton = { .tag = V_NIL, .rc = -1 };
static PValue trueSingleton = { .tag = V_BOOL, .rc = -1, .as.boolean = 1 };
static PValue falseSingleton = { .tag = V_BOOL, .rc = -1, .as.boolean = 0 };
PValue *p_nil(void) { return &nilSingleton; }
/* Tagged small integers (SMI): integers in range are encoded directly in the
   pointer (low bit set), requiring no heap allocation. Larger integers fall back
   to a heap V_INT box. */
PValue *raw_int(long long n) {
    if (n >= P_TAGGED_INT_MIN && n <= P_TAGGED_INT_MAX)
        return p_value_make_tagged_int(n);
    PValue *v = new_value(V_INT);
    v->as.integer = n;
    return v;
}
PValue *p_int(long long n) { return own(raw_int(n)); }
PValue *p_int_unchecked(long long n) { return own(raw_int(n)); }
PValue *p_float(double n) {
    PValue *v = new_value(V_FLOAT);
    v->as.real = n;
    return v;
}
PValue *p_bool(int64_t b) { return b ? &trueSingleton : &falseSingleton; }

PValue *raw_string_len(const char *s, int64_t len) {
    if (len < 0) len = 0;
    PValue *v = new_value(V_STRING);
    int64_t cap = len + 1;
    if (cap <= (int64_t)sizeof(v->as.string.small)) {
        cap = (int64_t)sizeof(v->as.string.small);
        v->as.string.data = v->as.string.small;
    } else v->as.string.data = (char *)xmalloc((size_t)cap);
    if (s && len) memcpy(v->as.string.data, s, (size_t)len);
    v->as.string.data[len] = '\0';
    v->as.string.len = len;
    v->as.string.cap = cap;
    v->as.string.strHashReady = 0;
    return v;
}
PValue *raw_string(const char *s) {
    return raw_string_len(s ? s : "", s ? (int64_t)strlen(s) : 0);
}
PValue *p_string_len(const char *s, int64_t len) { return own(raw_string_len(s, len)); }
PValue *p_string(const char *s) { return own(raw_string(s)); }
/* String literals are fresh mutable strings: each evaluation produces its own
   value so mutating one binding never affects another occurrence. */
PValue *p_literal_string(const char *s) { return raw_string(s ? s : ""); }

static void string_reserve(PValue *s, int64_t need) {
    if (need < 0) need = 0;
    if (s->as.string.len + need + 1 <= s->as.string.cap) return;
    int64_t cap = s->as.string.cap ? s->as.string.cap : 8;
    while (cap < s->as.string.len + need + 1) cap *= 2;
    if (s->as.string.data == s->as.string.small) {
        char *data = (char *)xmalloc((size_t)cap);
        memcpy(data, s->as.string.small, (size_t)s->as.string.len + 1);
        s->as.string.data = data;
    } else s->as.string.data = (char *)xrealloc(s->as.string.data, (size_t)cap);
    s->as.string.cap = cap;
}
static void string_append_raw(PValue *s, const char *data, int64_t len) {
    if (len <= 0) return;
    string_reserve(s, len);
    memcpy(s->as.string.data + s->as.string.len, data, (size_t)len);
    s->as.string.len += len;
    s->as.string.data[s->as.string.len] = '\0';
    s->as.string.strHashReady = 0; /* content mutated: drop cached hash */
}
/* In-place append used by the compiler's `s = s .. x` string-builder
   intrinsic when `s` is observed through other bindings: appending mutates
   the shared string object, so every alias observes the same content. */
void p_string_append_inplace(PValue *s, PValue *text) {
    if (!s || tagof(s) != V_STRING) return;
    check_not_frozen(s);
    PValue *t = text && tagof(text) == V_REF ? cell_get_borrowed(text->as.reference.cell) : text;
    if (t == s) return;
    PValue *piece = to_string_fresh(t);
    P_LOCK(valueMutex);
    string_append_raw(s, string_data(piece), string_size(piece));
    P_UNLOCK(valueMutex);
    if (piece != s) ref_or_release(piece);
}
static const char *string_data(PValue *v) {
    return (v && tagof(v) == V_STRING) ? v->as.string.data : "";
}
static int64_t string_size(PValue *v) {
    return (v && tagof(v) == V_STRING) ? v->as.string.len : 0;
}
long long p_string_length(PValue *v) {
    v = p_deref(v);
    return (v && tagof(v) == V_STRING) ? (long long)v->as.string.len : -1;
}

/* ============================ string builder ============================ */
struct PStringBuilder { char *data; int64_t len; int64_t cap; };
PStringBuilder *p_string_builder_new(PValue *initial) {
    PValue *text = initial && tagof(initial) == V_STRING ? initial : NULL;
    int64_t len = text ? text->as.string.len : 0;
    int64_t cap = len + 1;
    if (cap < 16) cap = 16;
    PStringBuilder *b = (PStringBuilder *)xmalloc(sizeof(PStringBuilder));
    b->data = (char *)xmalloc((size_t)cap);
    if (len) memcpy(b->data, text->as.string.data, (size_t)len);
    b->data[len] = '\0';
    b->len = len; b->cap = cap;
    return b; /* owned by the creator; freed explicitly at function exit */
}
void p_string_builder_append_literal(PStringBuilder *b, const char *text) {
    if (!b || !text) return;
    int64_t add = (int64_t)strlen(text);
    int64_t needed = b->len + add + 1;
    if (needed > b->cap) {
        int64_t cap = b->cap ? b->cap : 16;
        while (cap < needed) cap *= 2;
        b->data = (char *)xrealloc(b->data, (size_t)cap);
        b->cap = cap;
    }
    memcpy(b->data + b->len, text, (size_t)add + 1);
    b->len += add;
}
void p_string_builder_free(PStringBuilder *b) {
    if (!b) return;
    free(b->data);
    free(b);
}
PValue *p_string_builder_value(PStringBuilder *b) {
    return own(raw_string_len(b && b->data ? b->data : "", b ? b->len : 0));
}

/* ============================ containers ============================ */
PValue *raw_list(void) {
    PValue *v = new_value(V_LIST);
    v->as.list.storageKind = 1;
    v->as.list.width = 0;
    return v;
}
PValue *raw_map(void) { return new_value(V_MAP); }
PValue *p_list(void) { return own(raw_list()); }
PValue *p_map(void) { return own(raw_map()); }
PValue *raw_function(PFunction fn, PEnv *env, const char *referenceFlags, int64_t paramCount, int64_t kind) {
    PValue *v = new_value(V_FUNCTION);
    v->as.function.call = fn;
    v->as.function.env = retain_env(env);
    v->as.function.referenceFlags = referenceFlags;
    v->as.function.paramCount = paramCount;
    v->as.function.copyArgs = 0; /* arguments are shared references; no implicit copy */
    v->as.function.kind = (int)kind;
    return v;
}
PValue *p_function(PFunction fn, PEnv *env, const char *referenceFlags, int64_t paramCount, int64_t copyArgs, int64_t kind) {
    (void)copyArgs;
    return own(raw_function(fn, env, referenceFlags, paramCount, kind));
}

/* ============================ conversion helpers ============================ */
static double number(PValue *v) {
    if (!v) return 0;
    if (p_value_is_tagged_int(v)) return (double)p_value_tagged_int_value(v);
    switch (tagof(v)) {
        case V_FLOAT: return v->as.real;
        case V_INT: return (double)integer(v);
        case V_BOOL: return v->as.boolean;
        case V_STRING: return strtod(v->as.string.data, NULL);
        default: return 0;
    }
}
static long long integer(PValue *v) {
    if (!v) return 0;
    if (p_value_is_tagged_int(v)) return p_value_tagged_int_value(v);
    if (tagof(v) == V_INT) return v->as.integer;
    switch (tagof(v)) {
        case V_FLOAT: return (long long)v->as.real;
        case V_BOOL: return v->as.boolean;
        case V_STRING: return (long long)strtod(v->as.string.data, NULL);
        default: return 0;
    }
}
long long p_as_int(PValue *v) { return integer(v); }
int64_t p_is_int(PValue *v) { return v && (p_value_is_tagged_int(v) || tagof(v) == V_INT); }
/* Tag-aware type predicates: a tagged small integer is ONLY an integer, so it
   is never float/string/bool/list/map/etc. These must be used instead of raw
   `tagof(v) == V_X` comparisons wherever `v` may carry a tagged integer. */
int64_t p_is_float(PValue *v)   { return v && !p_value_is_tagged_int(v) && tagof(v) == V_FLOAT; }
int64_t p_is_string(PValue *v)  { return v && !p_value_is_tagged_int(v) && tagof(v) == V_STRING; }
int64_t p_is_bool(PValue *v)    { return v && !p_value_is_tagged_int(v) && tagof(v) == V_BOOL; }
int64_t p_is_list(PValue *v)    { return v && !p_value_is_tagged_int(v) && tagof(v) == V_LIST; }
int64_t p_is_map(PValue *v)     { return v && !p_value_is_tagged_int(v) && tagof(v) == V_MAP; }
int64_t p_is_nil(PValue *v)     { return !v || (!p_value_is_tagged_int(v) && tagof(v) == V_NIL); }
int64_t p_is_function(PValue *v){ return v && !p_value_is_tagged_int(v) && tagof(v) == V_FUNCTION; }
/* Safe tag reader: never dereferences a tagged small integer. Uses the raw
   field directly (NOT the tagof macro, to avoid recursion) since PValue is
   complete here. */
int p_value_tagof(PValue *v) {
    if (!v) return V_NIL;
    if (p_value_is_tagged_int(v)) return V_INT;
    return v->tag;
}
/* A heap value is "gone" (unreachable/dead) when flagged gcGone or with a
   negative rc. A tagged small integer is never a heap object, so it is never
   gone. Used by the GC sever pass on container elements that may hold SMIs. */
static int value_is_gone(PValue *v) {
    if (!v) return 0;
    if (p_value_is_tagged_int(v)) return 0;
    return v->gcGone || v->rc < 0;
}
int64_t p_is_ref(PValue *v)     { return v && !p_value_is_tagged_int(v) && tagof(v) == V_REF; }
int64_t p_truthy(PValue *v) {
    if (!v) return 0;
    if (p_value_is_tagged_int(v)) return p_value_tagged_int_value(v) != 0;
    if (tagof(v) == V_NIL) return 0;
    switch (tagof(v)) {
        case V_BOOL: return v->as.boolean;
        case V_INT: return integer(v) != 0;
        case V_FLOAT: return v->as.real != 0.0;
        case V_STRING: return v->as.string.len != 0;
        default: return 1;
    }
}
/* Owned, unregistered string form of `v`. */
static PValue *to_string_fresh(PValue *v) {
    if (!v) return raw_string_len("nil", 3);
    if (p_value_is_tagged_int(v)) {
        char buf[32];
        snprintf(buf, sizeof buf, "%lld", p_value_tagged_int_value(v));
        return raw_string(buf);
    }
    if (tagof(v) == V_NIL) return raw_string_len("nil", 3);
    char buf[128];
    switch (tagof(v)) {
        case V_STRING: return ref_or_borrow(v);
        case V_INT: snprintf(buf, sizeof buf, "%lld", integer(v)); return raw_string(buf);
        case V_FLOAT: snprintf(buf, sizeof buf, "%.15g", v->as.real); return raw_string(buf);
        case V_BOOL: return raw_string(v->as.boolean ? "true" : "false");
        case V_LIST: return raw_string("<list>");
        case V_MAP: {
            PValue *s = meta_string_or_null(v);
            return s ? s : raw_string("<map>");
        }
        case V_FUNCTION: return raw_string("<function>");
        case V_TASK: return raw_string("<task>");
        case V_MODULE: {
            const char *disp = module_display_name(v);
            if (disp && *disp) { snprintf(buf, sizeof buf, "<module %s>", disp); return raw_string(buf); }
            return raw_string("<module>");
        }
        case V_REF: return to_string_fresh(cell_get_borrowed(v->as.reference.cell));
        default: return raw_string("nil");
    }
}
PValue *p_to_string(PValue *v) { return own(to_string_fresh(v)); }

/* ============================ operators ============================ */
static PValue *concat_impl(PValue *a, PValue *b) {

    profile_add(&profStrConcat, 1);
    PValue *sa = to_string_fresh(a);
    PValue *sb = to_string_fresh(b);
    int64_t na = string_size(sa), nb = string_size(sb);
    PValue *out = raw_string_len("", 0);
    string_reserve(out, na + nb);
    if (na) memcpy(out->as.string.data, sa->as.string.data, (size_t)na);
    if (nb) memcpy(out->as.string.data + na, sb->as.string.data, (size_t)nb);
    out->as.string.len = na + nb;
    out->as.string.data[na + nb] = '\0';
    ref_or_release(sa);
    ref_or_release(sb);
    return out;
}
PValue *p_concat(PValue *a, PValue *b) {
    profile_add(&profCallConcat, 1);
    return own(concat_impl(a, b));
}

static PValue *add_impl(PValue *a, PValue *b) {
    if (p_is_string(a) || p_is_string(b)) return concat_impl(a, b);
    if (p_is_float(a) || p_is_float(b)) return p_float(number(a) + number(b));
    return raw_int(integer(a) + integer(b));
}
/* Binary-operator hook: left operand's hook wins, then the right's (with
   self always the hooked map). Returns an owned result or NULL. */
static PValue *meta_arith(int hook, PValue *a, PValue *b) {
    /* meta_hook_of is already safe on tagged small integers (tagof != V_MAP
       returns NULL without dereferencing), so a tagged-int operand does not
       block dispatch — the *other* operand may still carry the hook. */
    PValue *x = a ? p_deref(a) : NULL, *y = b ? p_deref(b) : NULL;
    PValue *h = meta_hook_of(x, hook);
    if (h) { PValue *args[2] = {x, y}; return own(meta_invoke(h, args, 2)); }
    h = meta_hook_of(y, hook);
    if (h) { PValue *args[2] = {y, x}; return own(meta_invoke(h, args, 2)); }
    return NULL;
}
PValue *p_add(PValue *a, PValue *b) {

    profile_add(&profOpAdd, 1);
    PValue *r = meta_arith(P_META_ADD, a, b);
    return r ? r : own(add_impl(a, b));
}
PValue *p_sub(PValue *a, PValue *b) {

    profile_add(&profOpSub, 1);
    PValue *r = meta_arith(P_META_SUBTRACT, a, b);
    if (r) return r;
    if (p_is_float(a) || p_is_float(b)) return p_float(number(a) - number(b));
    return own(raw_int(integer(a) - integer(b)));
}
PValue *p_mul(PValue *a, PValue *b) {

    profile_add(&profOpMul, 1);
    PValue *r = meta_arith(P_META_MULTIPLY, a, b);
    if (r) return r;
    if (p_is_float(a) || p_is_float(b)) return p_float(number(a) * number(b));
    return own(raw_int(integer(a) * integer(b)));
}
PValue *p_div(PValue *a, PValue *b) {

    profile_add(&profOpDiv, 1);
    PValue *r = meta_arith(P_META_DIVIDE, a, b);
    if (r) return r;
    double d = number(b);
    if (d == 0) { raise_error(P_ERR_MATH, "division by zero"); return p_nil(); }
    if (p_is_int(a) && p_is_int(b)) return own(raw_int(integer(a) / integer(b)));
    return own(p_float(number(a) / d));
}
PValue *p_mod(PValue *a, PValue *b) {

    profile_add(&profOpMod, 1);
    PValue *r = meta_arith(P_META_MODULO, a, b);
    if (r) return r;
    long long d = integer(b);
    if (!d) { raise_error(P_ERR_MATH, "modulo by zero"); return p_nil(); }
    return own(raw_int(integer(a) % d));
}
void p_div_zero(void) { p_raise(P_ERR_MATH, "division by zero"); }
void p_mod_zero(void) { p_raise(P_ERR_MATH, "modulo by zero"); }
PValue *p_neg(PValue *a) {

    profile_add(&profOpNeg, 1);
    if (p_is_float(a)) return p_float(-a->as.real);
    return own(raw_int(-integer(a)));
}
PValue *p_not(PValue *a) { return p_bool(!p_truthy(a)); }
PValue *p_logic_and(PValue *a, PValue *b) { return p_bool(p_truthy(a) && p_truthy(b)); }
PValue *p_logic_or(PValue *a, PValue *b) { return p_bool(p_truthy(a) || p_truthy(b)); }
PValue *p_bit_not(PValue *a) { return own(raw_int(~integer(a))); }
PValue *p_bit_and(PValue *a, PValue *b) { return own(raw_int(integer(a) & integer(b))); }
PValue *p_bit_or(PValue *a, PValue *b) { return own(raw_int(integer(a) | integer(b))); }
PValue *p_bit_xor(PValue *a, PValue *b) { return own(raw_int(integer(a) ^ integer(b))); }
PValue *p_shift_left(PValue *a, PValue *b) {
    unsigned n = (unsigned)integer(b) & 63u;
    return own(raw_int((long long)((unsigned long long)integer(a) << n)));
}
PValue *p_shift_right(PValue *a, PValue *b) {
    unsigned n = (unsigned)integer(b) & 63u;
    return own(raw_int(integer(a) >> n));
}

/* Structural equality for lists/maps, computed iteratively with an
   explicit worklist. Pairs already being compared are remembered, so
   cyclic structures terminate (coinductive semantics: a pair assumed equal
   while its children are checked) and shared substructures are compared
   only once. Scalars keep their fast paths in equal() below and never
   reach this function. */
typedef struct { PValue *a, *b; } EqPair;
typedef struct {
    EqPair *todo; size_t todoLen, todoCap;
    EqPair *seen; size_t seenLen, seenCap;
} EqWork;
static void eq_push(EqWork *w, PValue *a, PValue *b) {
    for (size_t i = 0; i < w->seenLen; i++)
        if (w->seen[i].a == a && w->seen[i].b == b) return;
    if (w->seenLen == w->seenCap) {
        w->seenCap = w->seenCap ? w->seenCap * 2 : 16;
        w->seen = (EqPair *)xrealloc(w->seen, w->seenCap * sizeof(EqPair));
    }
    w->seen[w->seenLen].a = a; w->seen[w->seenLen].b = b; w->seenLen++;
    if (w->todoLen == w->todoCap) {
        w->todoCap = w->todoCap ? w->todoCap * 2 : 16;
        w->todo = (EqPair *)xrealloc(w->todo, w->todoCap * sizeof(EqPair));
    }
    w->todo[w->todoLen].a = a; w->todo[w->todoLen].b = b; w->todoLen++;
}
static PValue *eq_deref(PValue *v) {
    if (v && tagof(v) == V_REF) v = cell_get_borrowed(v->as.reference.cell);
    return v ? v : p_nil();
}
/* Compare a raw integer (from a packed integer-only list) with a boxed
   value under the usual numeric equality rules. */
static int eq_int_vs_value(long long raw, PValue *v) {
    v = eq_deref(v);
    if (p_is_int(v)) return v->as.integer == raw;
    if (tagof(v) == V_FLOAT) return (double)raw == v->as.real;
    return 0;
}
static int eq_packed_value(PValue *list,size_t idx,PValue *v) {
    v=eq_deref(v);
    switch(list->as.list.storageKind) {
        case P_LIST_INT:return eq_int_vs_value(list_load_int(list,idx),v);
        case P_LIST_BOOL:return tagof(v) == V_BOOL&&v->as.boolean==(list_load_int(list,idx)!=0);
        case P_LIST_FLOAT:return (p_is_int(v)||tagof(v) == V_FLOAT)&&list_load_float(list,idx)==number(v);
        default:return 0;
    }
}
static int eq_packed_pair(PValue *a,size_t ai,PValue *b,size_t bi) {
    int ak=a->as.list.storageKind,bk=b->as.list.storageKind;
    if(ak==P_LIST_BOOL||bk==P_LIST_BOOL)return ak==P_LIST_BOOL&&bk==P_LIST_BOOL&&list_load_int(a,ai)==list_load_int(b,bi);
    double av=ak==P_LIST_FLOAT?list_load_float(a,ai):(double)list_load_int(a,ai);
    double bv=bk==P_LIST_FLOAT?list_load_float(b,bi):(double)list_load_int(b,bi);
    return av==bv;
}
static int structural_equal(PValue *a, PValue *b) {
    EqWork w;
    memset(&w, 0, sizeof(w));
    int result = 1;
    eq_push(&w, a, b);
    while (w.todoLen && result) {
        EqPair cur = w.todo[--w.todoLen];
        PValue *x = eq_deref(cur.a), *y = eq_deref(cur.b);
        if (x == y) continue;
        if ((p_is_int(x) || tagof(x) == V_FLOAT) && (p_is_int(y) || tagof(y) == V_FLOAT)) {
            if (number(x) != number(y)) result = 0;
            continue;
        }
        if (tagof(x) != tagof(y)) { result = 0; break; }
        switch (tagof(x)) {
            case V_STRING:
                if (x->as.string.len != y->as.string.len ||
                    memcmp(x->as.string.data, y->as.string.data, (size_t)x->as.string.len) != 0) result = 0;
                break;
            case V_BOOL:
                if (x->as.boolean != y->as.boolean) result = 0;
                break;
            case V_NIL:
                break;
            case V_LIST: {
                if (x->as.list.len != y->as.list.len) { result = 0; break; }
                for (size_t i = 0; i < x->as.list.len && result; i++) {
                    int xPacked=x->as.list.storageKind, yPacked=y->as.list.storageKind;
                    if(xPacked&&yPacked) { if(!eq_packed_pair(x,i,y,i))result=0; }
                    else if(xPacked) { if(!eq_packed_value(x,i,y->as.list.items[i]))result=0; }
                    else if(yPacked) { if(!eq_packed_value(y,i,x->as.list.items[i]))result=0; }
                    else eq_push(&w,x->as.list.items[i],y->as.list.items[i]);
                }
                break;
            }
            case V_MAP: {
                long long nx = x->as.map.viewEnv ? env_visible_count(x->as.map.viewEnv)
                                                  : (long long)x->as.map.len;
                long long ny = y->as.map.viewEnv ? env_visible_count(y->as.map.viewEnv)
                                                  : (long long)y->as.map.len;
                if (nx != ny) { result = 0; break; }
                if (!x->as.map.viewEnv && !y->as.map.viewEnv) {
                    for (Entry *e = x->as.map.first; e && result; e = e->next) {
                        Entry *f = map_find_key(y, e->keyValue);
                        if (!f) result = 0;
                        else eq_push(&w, e->value, f->value);
                    }
                } else if (!x->as.map.viewEnv) {
                    /* Plain x against a globals view y: env keys are strings. */
                    for (Entry *e = x->as.map.first; e && result; e = e->next) {
                        PValue *kv = eq_deref(e->keyValue);
                        if (tagof(kv) != V_STRING) { result = 0; break; }
                        PValue *yv = env_get_borrowed(y->as.map.viewEnv, string_data(kv));
                        if (!yv) result = 0;
                        else eq_push(&w, e->value, yv);
                    }
                } else {
                    for (long long i = 0; i < nx && result; i++) {
                        EnvEntry *ee = env_visible_entry(x->as.map.viewEnv, i);
                        if (!ee) continue;
                        PValue *xv = env_get_borrowed(x->as.map.viewEnv, ee->key);
                        PValue *yv;
                        if (y->as.map.viewEnv) {
                            yv = env_get_borrowed(y->as.map.viewEnv, ee->key);
                        } else {
                            Entry *f = map_find_string(y, ee->key);
                            yv = f ? f->value : NULL;
                        }
                        if (!yv) result = 0;
                        else eq_push(&w, xv, yv);
                    }
                }
                break;
            }
            default:
                result = 0; /* functions/tasks: identity only (handled above) */
                break;
        }
    }
    free(w.todo);
    free(w.seen);
    return result;
}
static int equal(PValue *a, PValue *b) {
    if (!a) a = p_nil();
    if (!b) b = p_nil();
    if (tagof(a) == V_REF) a = cell_get_borrowed(a->as.reference.cell);
    if (tagof(b) == V_REF) b = cell_get_borrowed(b->as.reference.cell);
    if (!a) a = p_nil();
    if (!b) b = p_nil();
    if (a == b) return 1;
    if ((p_is_int(a) || tagof(a) == V_FLOAT) && (p_is_int(b) || tagof(b) == V_FLOAT))
        return number(a) == number(b);
    if (tagof(a) != tagof(b)) return 0;
    if (tagof(a) == V_STRING) {
        if (a->as.string.len != b->as.string.len) return 0;
        return memcmp(a->as.string.data, b->as.string.data, (size_t)a->as.string.len) == 0;
    }
    if (tagof(a) == V_BOOL) return a->as.boolean == b->as.boolean;
    if (tagof(a) == V_LIST || tagof(a) == V_MAP) return structural_equal(a, b);
    if (tagof(a) == V_NIL) return 1;
    return 0;
}
/* onCompare: *out receives (a < b) when either operand carries the hook. */
static int meta_try_lt(PValue *a, PValue *b, int *out) {
    PValue *h = meta_hook_of(a, P_META_COMPARE);
    if (h) {
        PValue *args[2] = {a, b};
        PValue *r = meta_invoke(h, args, 2);
        *out = p_truthy(r);
        if (r) ref_or_release(r);
        return 1;
    }
    h = meta_hook_of(b, P_META_COMPARE);
    if (h) {
        PValue *args[2] = {b, a};
        PValue *r = meta_invoke(h, args, 2);
        int t = p_truthy(r);
        if (r) ref_or_release(r);
        *out = !t;
        return 1;
    }
    return 0;
}
PValue *p_cmp(PValue *a, PValue *b, int64_t op) {
    {
        PValue *aa = a ? p_deref(a) : NULL, *bb = b ? p_deref(b) : NULL;
        if (op == 0 || op == 1) {
            PValue *h = meta_hook_of(aa, P_META_EQUAL);
            PValue *self = aa, *other = bb;
            if (!h) { h = meta_hook_of(bb, P_META_EQUAL); self = bb; other = aa; }
            if (h) {
                PValue *args[2] = {self, other};
                PValue *r = meta_invoke(h, args, 2);
                int t = p_truthy(r);
                if (r) ref_or_release(r);
                return p_bool(op == 0 ? t : !t);
            }
        } else {
            int lt = 0, handled = 0;
            if (op == 2) handled = meta_try_lt(aa, bb, &lt);
            else if (op == 4) handled = meta_try_lt(bb, aa, &lt);
            else if (op == 3) { handled = meta_try_lt(bb, aa, &lt); lt = !lt; }
            else if (op == 5) { handled = meta_try_lt(aa, bb, &lt); lt = !lt; }
            if (handled) return p_bool(lt);
        }
    }
    int c = 0;
    if (a && tagof(a) == V_STRING && b && tagof(b) == V_STRING) { profile_add(&profStrCmp, 1); c = strcmp(a->as.string.data, b->as.string.data); }
    else {
        double x = number(a), y = number(b);
        c = x < y ? -1 : x > y ? 1 : 0;
    }
    int eq = equal(a, b), r = 0;
    switch (op) {
        case 0: r = eq; break;
        case 1: r = !eq; break;
        case 2: r = c < 0; break;
        case 3: r = c <= 0; break;
        case 4: r = c > 0; break;
        case 5: r = c >= 0; break;
    }
    return p_bool(r);
}

/* ============================ error handling ============================ */
static const char *error_type_name(int64_t type) {
    switch (type) {
        case P_ERR_MATH: return "Math";
        case P_ERR_TYPE: return "Type";
        case P_ERR_INDEX: return "Index";
        case P_ERR_MEMORY: return "Memory";
        case P_ERR_IO: return "IO";
        case P_ERR_USER: return "User";
        default: return "Error";
    }
}
/* Owned, unregistered error map {message, type}. */
static PValue *make_error_map_owned(PValue *message, PValue *type) {
    PValue *e = raw_map();
    PValue *msg = message ? ref_or_borrow(message) : raw_string("");
    PValue *ty = type ? ref_or_borrow(type) : raw_string("Error");
    PValue *mk = raw_string("message"), *tk = raw_string("type");
    map_set_value(e, mk, msg);
    map_set_value(e, tk, ty);
    ref_or_release(mk);
    ref_or_release(tk);
    ref_or_release(msg);
    ref_or_release(ty);
    return e;
}
static PValue *make_error_from_ids(int64_t type, const char *message) {
    return make_error_map_owned(raw_string(message ? message : ""), raw_string(error_type_name(type)));
}
static void reset_flow(void) {
    ThreadState *st = thread_state();
    if (st->flowValue) { ref_or_release(st->flowValue); st->flowValue = NULL; }
    st->flowKind = 0;
}
static void raise_value_owned(PValue *error) {
    ThreadState *st = thread_state();
    PExcFrame *frame = st->excTop;
    if (!frame) {
        PValue *text = to_string_fresh(error);
        fprintf(stderr, "piskra: uncaught error: %s\n", string_data(text));
        fflush(stderr);
        if (text) ref_or_release(text);
        if (error) ref_or_release(error);
        exit(1);
    }
    if (frame->error) ref_or_release(frame->error);
    frame->error = error;
    longjmp(frame->env, 1);
}
void p_raise(int64_t type, const char *message) {
    raise_value_owned(make_error_from_ids(type, message));
}
static void raise_error(int64_t type, const char *message) { p_raise(type, message); }
/* Takes ownership of `error` (registered or not); never returns. */
void p_raise_value(PValue *error) {
    raise_value_owned(error ? error : make_error_from_ids(P_ERR_USER, "error"));
}
void p_rethrow(PValue *error) {
    PValue *err;
    if (error && tagof(error) == V_MAP) {
        PValue *msg = field_fresh(error, "message");
        PValue *ty = field_fresh(error, "type");
        err = make_error_map_owned(msg, ty);
        ref_or_release(msg);
        ref_or_release(ty);
    } else {
        PValue *m = error ? to_string_fresh(error) : raw_string("rethrow");
        err = make_error_map_owned(m, raw_string("Error"));
        ref_or_release(m);
    }
    raise_value_owned(err);
}
PValue *p_make_error(PValue *message, PValue *type) {
    PValue *msg = message ? to_string_fresh(message) : raw_string("");
    PValue *ty = type ? to_string_fresh(type) : raw_string("Error");
    PValue *e = make_error_map_owned(msg, ty);
    ref_or_release(msg);
    ref_or_release(ty);
    return own(e);
}
/* Stores an owned reference to `value` as a pending return. */
void p_flow_return(PValue *value) {
    ThreadState *st = thread_state();
    if (st->flowValue) ref_or_release(st->flowValue);
    st->flowKind = 1;
    st->flowValue = ref_or_borrow(value ? value : p_nil());
}
void p_flow_break(void) { thread_state()->flowKind = 2; }
void p_flow_continue(void) { thread_state()->flowKind = 3; }
/* Transfers ownership of the pending flow value to the caller; no pending
   flow yields nil with rc < 0. */
void p_flow_take(int64_t *status, PValue **value) {
    ThreadState *st = thread_state();
    *status = st->flowKind;
    if (st->flowKind == 1 && st->flowValue) {
        *value = st->flowValue;
    } else {
        if (st->flowValue) ref_or_release(st->flowValue);
        *value = p_nil();
    }
    st->flowKind = 0;
    st->flowValue = NULL;
}

/* Invoke a function body directly, bypassing async/thread dispatch.
   Trampolines (workers, fibers, try arms) use this: the task already
   decided how the body runs; dispatching again would re-spawn it. */
static PValue *call_body(PValue *fnValue, int64_t argc, PValue **argv) {
    PValue *fn = p_deref(fnValue);
    if (!fn || tagof(fn) != V_FUNCTION || !fn->as.function.call) {
        raise_error(P_ERR_TYPE, "attempt to call a non-function");
        return p_nil();
    }
    if (argc < 0) { raise_error(P_ERR_TYPE, "invalid argument count"); return p_nil(); }
    PValue *result = fn->as.function.call(fn->as.function.env, argc, argv);
    return result ? result : p_nil();
}

/* Execute a callable under a fresh exception frame with resource-stack
   unwinding. Returns 0 on normal completion, 1 if an exception escaped.
   `*outResult` (optional) receives an OWNED result on success; `*outError`
   (optional) receives an OWNED error map on failure. */
static int call_guarded(PValue *fn, int64_t argc, PValue **argv, PValue **outResult, PValue **outError) {
    ThreadState *st = thread_state();
    PExcFrame frame;
    frame.prev = st->excTop;
    frame.error = NULL;
    frame.resMark = p_mark();
    P_LOCK(threadMutex);
    frame.next = excFrames;
    excFrames = &frame;
    P_UNLOCK(threadMutex);
    st->excTop = &frame;
    if (setjmp(frame.env) == 0) {
        PValue *r = call_body(fn, argc, argv);
        st->excTop = frame.prev;
        P_LOCK(threadMutex);
        excFrames = frame.next;
        P_UNLOCK(threadMutex);
        if (outResult) *outResult = r; /* stays registered on the caller's stack */
        if (frame.error) ref_or_release(frame.error);
        if (outError) *outError = NULL;
        return 0;
    }
    st->excTop = frame.prev;
    P_LOCK(threadMutex);
    excFrames = frame.next;
    P_UNLOCK(threadMutex);
    pop_to(frame.resMark, 0); /* release temporaries created inside the unwound call */
    st->metaGuardLen = 0; /* unwound hooks are gone; never leave a map muted */
    if (outError) *outError = frame.error;
    else if (frame.error && frame.error->rc >= 0) ref_or_release(frame.error);
    if (outResult) *outResult = p_nil();
    return 1;
}

static void take_flow(int64_t *outStatus, PValue **outValue, PValue *normalValue) {
    int64_t flowStatus = 0;
    PValue *flowValue = p_nil();
    p_flow_take(&flowStatus, &flowValue);
    if (flowStatus == 1) { *outStatus = P_TRY_RETURN; *outValue = flowValue; }
    else if (flowStatus == 2) { *outStatus = P_TRY_BREAK; *outValue = p_nil(); }
    else if (flowStatus == 3) { *outStatus = P_TRY_CONTINUE; *outValue = p_nil(); }
    else { *outStatus = P_TRY_NORMAL; *outValue = ref_or_borrow(normalValue ? normalValue : p_nil()); }
}

void p_try_exec(PValue *tryFn, PValue *catchFn, PValue *finallyFn,
                int64_t *outStatus, PValue **outValue, PValue **outError) {
    *outStatus = P_TRY_NORMAL;
    *outValue = p_nil();
    *outError = p_nil();
    int64_t entryMark = p_mark();
    reset_flow();

    int64_t status = P_TRY_NORMAL;
    PValue *value = p_nil(); /* owned */
    PValue *error = NULL;    /* owned */

    PValue *result = NULL, *thrown = NULL;
    int failed = call_guarded(tryFn, 0, NULL, &result, &thrown);
    if (!failed) {
        /* take_flow retains an independent owned reference; the registered
           call result is released by the final pop_to(entryMark). */
        take_flow(&status, &value, result);
    } else {
        status = P_TRY_EXCEPTION;
        error = thrown;
    }

    if (status == P_TRY_EXCEPTION && catchFn && tagof(catchFn) == V_FUNCTION) {
        PValue *caughtError = error ? error : p_nil();
        error = NULL;
        PValue *cr = NULL, *cthrown = NULL;
        PValue *cargv[1] = { caughtError };
        reset_flow();
        int64_t cstatus; PValue *cvalue = p_nil();
        int cfailed = call_guarded(catchFn, 1, cargv, &cr, &cthrown);
        ref_or_release(caughtError);
        if (!cfailed) {
            take_flow(&cstatus, &cvalue, cr);
            if (value) ref_or_release(value);
            value = cvalue;
            status = cstatus;
        } else {
            if (value) ref_or_release(value);
            value = p_nil();
            status = P_TRY_EXCEPTION;
            error = cthrown;
        }
    }

    if (finallyFn && tagof(finallyFn) == V_FUNCTION) {
        PValue *fr = NULL, *fthrown = NULL;
        reset_flow();
        int64_t fstatus; PValue *fvalue = p_nil();
        int ffailed = call_guarded(finallyFn, 0, NULL, &fr, &fthrown);
        if (ffailed) {
            if (value) ref_or_release(value);
            value = p_nil();
            if (error) ref_or_release(error);
            error = fthrown;
            status = P_TRY_EXCEPTION;
        } else {
            take_flow(&fstatus, &fvalue, fr);
            if (fstatus != P_TRY_NORMAL) {
                /* an explicit return/break/continue inside finally overrides */
                if (value) ref_or_release(value);
                value = fvalue;
                if (error) ref_or_release(error);
                error = NULL;
                status = fstatus;
            } else if (fvalue && fvalue->rc >= 0) {
                ref_or_release(fvalue);
            }
        }
    }

    pop_to(entryMark, 0);
    *outStatus = status;
    if (status == P_TRY_EXCEPTION) {
        /* Owned, registered on the caller's resource stack: the enclosing
           statement scope releases it, or the caller rethrows/returns it. */
        *outError = own(error ? error : p_nil());
        if (value) ref_or_release(value);
    } else {
        *outValue = own(value ? value : p_nil());
        if (error) ref_or_release(error);
    }
}

PValue *p_warn_fn(int64_t argc, PValue **argv) {
    P_LOCK(printMutex);
    fputs("warning: ", stderr);
    for (int64_t i = 0; i < argc; i++) {
        if (i) fputs(" ", stderr);
        PValue *s = to_string_fresh(p_deref(argv[i]));
        fputs(string_data(s), stderr);
        if (s) ref_or_release(s);
    }
    fputc('\n', stderr);
    fflush(stderr);
    P_UNLOCK(printMutex);
    return p_nil();
}
/* Owned, unregistered error built from (message, type) builtin arguments. */
static PValue *error_from_args(int64_t argc, PValue **argv) {
    PValue *msg = argc > 0 ? to_string_fresh(p_deref(argv[0])) : raw_string("error");
    PValue *ty;
    PValue *tyArg = argc > 1 ? p_deref(argv[1]) : NULL;
    if (tyArg && tagof(tyArg) != V_NIL) ty = to_string_fresh(tyArg);
    else ty = raw_string("User");
    PValue *err = make_error_map_owned(msg, ty);
    ref_or_release(msg);
    ref_or_release(ty);
    return err;
}
PValue *p_error_fn(int64_t argc, PValue **argv) {
    raise_value_owned(error_from_args(argc, argv));
    return p_nil();
}
PValue *p_throw_fn(int64_t argc, PValue **argv) {
    /* throw(errorMap) rethrows that error; throw(message, type) creates one */
    PValue *first = argc >= 1 ? p_deref(argv[0]) : NULL;
    if (first && tagof(first) == V_MAP) {
        PValue *msg = field_fresh(first, "message");
        PValue *ty = field_fresh(first, "type");
        PValue *err = make_error_map_owned(msg, ty);
        ref_or_release(msg);
        ref_or_release(ty);
        raise_value_owned(err);
        return p_nil();
    }
    raise_value_owned(error_from_args(argc, argv));
    return p_nil();
}
PValue *p_error_types(void) {
    static const char *names[] = { "Math", "Type", "Index", "Memory", "IO", "User" };
    PValue *m = raw_map();
    for (int i = 0; i < 6; i++) {
        PValue *v = raw_string(names[i]);
        map_set_string(m, names[i], v);
        ref_or_release(v);
    }
    return own(m);
}

/* ============================ maps ============================ */
/* Internal helpers here always return OWNED, UNREGISTERED references (or
   immortal singletons). Exported p_* entry points wrap them with own(). */
/* ============================ map hashing ============================ */
/* Insertion-ordered hash map: entries are chained through Entry.next in
   insertion order (the iteration order, unchanged) and simultaneously
   through Entry.hashNext in a power-of-two bucket table. Lookups hash the
   key and scan a single bucket. The one hard invariant: equal keys hash
   equal. Numerics hash through their double value (matching equal()'s
   number() comparison, with -0.0 normalized); containers hash
   structurally with a depth cap, which terminates on cyclic keys and is
   still a pure function of the (possibly infinite) unfolding, so
   coinductively equal keys hash equal. */
static unsigned long long hash_mix(unsigned long long x) {
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}
static unsigned long long hash_number_value(double d) {
    if (d == 0) d = 0; /* normalize -0.0 */
    unsigned long long bits;
    memcpy(&bits, &d, sizeof(bits));
    return hash_mix(bits ^ 0x4E554DULL);
}
static unsigned long long hash_bytes(const char *data, int64_t len) {
    unsigned long long h = 1469598103934665603ULL; /* FNV-1a offset basis */
    for (int64_t i = 0; i < len; i++) { h ^= (unsigned char)data[i]; h *= 1099511628211ULL; }
    return h ^ hash_mix((unsigned long long)len + 0x9E3779B97F4A7C15ULL);
}
#define VALUE_HASH_MAX_DEPTH 64
static unsigned long long value_hash(PValue *v, int depth) {
    if (!v) v = p_nil();
    if (p_value_is_tagged_int(v)) return hash_number_value((double)p_value_tagged_int_value(v));
    if (tagof(v) == V_REF) v = cell_get_borrowed(v->as.reference.cell);
    if (!v) v = p_nil();
    switch (tagof(v)) {
        case V_INT: case V_FLOAT:
            return hash_number_value(number(v));
        case V_STRING: {
            if (v->as.string.strHashReady) { profile_add(&profHashStrHit, 1); return v->as.string.strHash; }
            profile_add(&profHashStrCompute, 1);
            unsigned long long h = hash_bytes(string_data(v), string_size(v)) ^ 0x535452ULL;
            v->as.string.strHash = h;
            v->as.string.strHashReady = 1;
            return h;
        }
        case V_BOOL:
            return hash_mix(v->as.boolean ? 0xB001ULL : 0xB002ULL);
        case V_NIL:
            return 0x1111ULL;
        case V_LIST: {
            unsigned long long h = hash_mix((unsigned long long)v->as.list.len ^ 0x1215ULL);
            if (depth <= 0) return h;
            if (v->as.list.storageKind) {
                for (size_t i = 0; i < v->as.list.len; i++) {
                    unsigned long long eh;
                    if(v->as.list.storageKind==P_LIST_BOOL)eh=hash_mix(list_load_int(v,i)?0xB001ULL:0xB002ULL);
                    else if(v->as.list.storageKind==P_LIST_FLOAT)eh=hash_number_value(list_load_float(v,i));
                    else eh=hash_number_value((double)list_load_int(v,i));
                    h=hash_mix(h^eh);
                }
            } else {
                for (size_t i = 0; i < v->as.list.len; i++)
                    h = hash_mix(h ^ value_hash(v->as.list.items[i], depth - 1));
            }
            return h;
        }
        case V_MAP: {
            unsigned long long h;
            if (v->as.map.viewEnv) {
                long long n = env_visible_count(v->as.map.viewEnv);
                h = hash_mix((unsigned long long)n ^ 0x4D4150ULL);
                if (depth <= 0) return h;
                for (long long i = 0; i < n; i++) {
                    EnvEntry *e = env_visible_entry(v->as.map.viewEnv, i);
                    if (!e) continue;
                    unsigned long long eh = hash_bytes(e->key, (int64_t)strlen(e->key)) ^
                        hash_mix(value_hash(env_get_borrowed(v->as.map.viewEnv, e->key), depth - 1));
                    h += eh; /* commutative: map equality ignores order */
                }
                return h;
            }
            h = hash_mix((unsigned long long)v->as.map.len ^ 0x4D4150ULL);
            if (depth <= 0) return h;
            for (Entry *e = v->as.map.first; e; e = e->next) {
                unsigned long long eh = value_hash(e->keyValue, depth - 1) ^
                    hash_mix(value_hash(e->value, depth - 1) + 0x9E3779B97F4A7C15ULL);
                h += eh; /* commutative: map equality ignores order */
            }
            return h;
        }
        default: /* functions, tasks: identity hash, matching identity equality */
            return hash_mix((unsigned long long)(uintptr_t)v ^ 0xF0C7ULL);
    }
}
static void map_bucket_insert(PValue *m, Entry *e) {
    size_t idx = (size_t)e->hash & (m->mapBucketCount - 1);
    e->hashNext = m->mapBuckets[idx];
    m->mapBuckets[idx] = e;
}
static void map_bucket_remove(PValue *m, Entry *e) {
    if (!m->mapBuckets) return;
    size_t idx = (size_t)e->hash & (m->mapBucketCount - 1);
    Entry **link = &m->mapBuckets[idx];
    while (*link) {
        if (*link == e) { *link = e->hashNext; return; }
        link = &(*link)->hashNext;
    }
}
static void map_buckets_grow(PValue *m) {
    size_t nc = m->mapBucketCount ? m->mapBucketCount * 2 : 16;
    Entry **nb = (Entry **)xcalloc(nc, sizeof(Entry *));
    for (Entry *e = m->as.map.first; e; e = e->next) {
        e->hash = value_hash(e->keyValue, VALUE_HASH_MAX_DEPTH);
        size_t idx = (size_t)e->hash & (nc - 1);
        e->hashNext = nb[idx];
        nb[idx] = e;
    }
    free(m->mapBuckets);
    m->mapBuckets = nb;
    m->mapBucketCount = nc;
}
/* Small maps (especially parsed records) avoid a separate bucket allocation.
   The insertion chain remains authoritative; once it reaches eight entries,
   build the hash table from that chain and use it for subsequent lookups. */
static void map_link_entry(PValue *m, Entry *e) {
    e->next = NULL;
    e->hashNext = NULL;
    if (m->as.map.last) m->as.map.last->next = e;
    else m->as.map.first = e;
    m->as.map.last = e;
    m->as.map.len++;
    m->as.map.gen++;
    if (!m->mapBuckets) {
        if (m->as.map.len >= 8) map_buckets_grow(m);
    } else {
        map_bucket_insert(m, e);
        if (m->as.map.len > m->mapBucketCount * 2) map_buckets_grow(m);
    }
}
static Entry *map_find_key(PValue *m, PValue *key) {

    profile_add(&profMapFindKey, 1);
    if (m->mapBuckets) {
        unsigned long long h = value_hash(key, VALUE_HASH_MAX_DEPTH);
        for (Entry *e = m->mapBuckets[h & (m->mapBucketCount - 1)]; e; e = e->hashNext)
            if (e->hash == h && (e->keyValue == key || equal(e->keyValue, key))) return e;
        return NULL;
    }
    for (Entry *e = m->as.map.first; e; e = e->next)
        if (e->keyValue == key || equal(e->keyValue, key)) return e;
    return NULL;
}
static Entry *map_find_string(PValue *m, const char *key) {

    profile_add(&profMapFindString, 1);
    int64_t klen = (int64_t)strlen(key);
    if (m->mapBuckets) {
        unsigned long long h = hash_bytes(key, klen) ^ 0x535452ULL;
        for (Entry *e = m->mapBuckets[h & (m->mapBucketCount - 1)]; e; e = e->hashNext) {
            PValue *kv = e->keyValue;
            if (e->hash == h && kv && tagof(kv) == V_STRING && kv->as.string.len == klen &&
                memcmp(kv->as.string.data, key, (size_t)klen) == 0)
                return e;
        }
        return NULL;
    }
    for (Entry *e = m->as.map.first; e; e = e->next) {
        PValue *kv = e->keyValue;
        if (kv && tagof(kv) == V_STRING && kv->as.string.len == klen &&
            memcmp(kv->as.string.data, key, (size_t)klen) == 0)
            return e;
    }
    return NULL;
}
/* ============================ hidden classes ============================
   Record-shaped maps (e.g. JSON objects) carry a hidden class (Shape) that
   interns their key set, plus a slots[] cache of Entry* indexed by the shape.
   Field/key reads resolve the slot in O(1) instead of hashing the key. The
   Entry chain stays the source of truth, so iteration, stringify, equality
   and deletion all keep working unchanged. Any mutation that changes the key
   set (a new key, or a deletion) invalidates the cache and the map reverts
   to a plain generic map for the rest of its life. */
struct Shape {
    int64_t id;
    int64_t nkeys;
    char **keys;        /* sorted, owned (copied) */
    Shape *next;        /* interning chain */
};
static Shape *shapesHead = NULL;
static int64_t shapesNextId = 0;

static int shape_strcmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}
/* Intern a shape for the given key set (order-independent: sorted before
   comparison). Returns an immortal, shared descriptor. */
static Shape *shape_intern(char **keys, int64_t n) {
    qsort(keys, (size_t)n, sizeof(char *), shape_strcmp);
    for (Shape *s = shapesHead; s; s = s->next) {
        if (s->nkeys != n) continue;
        int64_t i = 0;
        for (; i < n; i++) if (strcmp(s->keys[i], keys[i]) != 0) break;
        if (i == n) return s;
    }
    Shape *s = (Shape *)xmalloc(sizeof(Shape));
    s->id = shapesNextId++;
    s->nkeys = n;
    s->keys = (char **)xmalloc(sizeof(char *) * (size_t)n);
    for (int64_t i = 0; i < n; i++) s->keys[i] = copy_cstr(keys[i]);
    s->next = shapesHead;
    shapesHead = s;
    return s;
}
/* Slot index for `key` within shape `s`, or -1 if absent. Slots are ordered
   by the sorted key array, so a binary search applies. */
static int64_t shape_slot(Shape *s, const char *key) {
    if (!s || !key) return -1;
    int64_t lo = 0, hi = s->nkeys - 1;
    while (lo <= hi) {
        int64_t mid = lo + (hi - lo) / 2;
        int c = strcmp(s->keys[mid], key);
        if (c == 0) return mid;
        if (c < 0) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}
/* Fast Entry* lookup for a string key on a shaped map; falls back to a chain
   scan when the map has no shape or the key is absent. */
static Entry *record_get_entry(PValue *m, const char *key) {
    Shape *s = m->as.map.shape;
    if (!s) return map_find_string(m, key);
    int64_t slot = shape_slot(s, key);
    if (slot < 0) return NULL;
    return m->as.map.slots[slot];
}
/* Drop the hidden class and slot cache (the map becomes a plain generic map). */
static void record_invalidate(PValue *m) {
    if (m && m->as.map.shape) {
        free(m->as.map.slots);
        m->as.map.slots = NULL;
        m->as.map.shape = NULL;
        m->as.map.sealed = 0;
    }
}
void p_map_make_record(PValue *m) {
    if (!m || tagof(m) != V_MAP) return;
    if (m->as.map.viewEnv || m->meta || m->as.map.shape) return;
    int64_t n = 0;
    for (Entry *e = m->as.map.first; e; e = e->next) {
        if (!e->keyValue || tagof(e->keyValue) != V_STRING) return; /* non-string key: not a record */
        n++;
    }
    if (n == 0) return;
    char *small[8];
    char **keys = n <= (int64_t)(sizeof(small) / sizeof(small[0])) ? small : (char **)xmalloc(sizeof(char *) * (size_t)n);
    int64_t i = 0;
    for (Entry *e = m->as.map.first; e; e = e->next) keys[i++] = (char *)string_data(e->keyValue);
    Shape *s = shape_intern(keys, n);
    if (keys != small) free(keys);
    Entry **slots = (Entry **)xcalloc((size_t)s->nkeys, sizeof(Entry *));
    for (Entry *e = m->as.map.first; e; e = e->next) {
        int64_t slot = shape_slot(s, string_data(e->keyValue));
        if (slot >= 0) slots[slot] = e;
    }
    m->as.map.shape = s;
    m->as.map.slots = slots;
    m->as.map.sealed = 0;
}
/* Build a record shape for `m` and mark it sealed (immutable). Used for object
   literals and parsed JSON records, whose key sets never change. */
void p_map_make_record_sealed(PValue *m) {
    p_map_make_record(m);
    if (m && tagof(m) == V_MAP && m->as.map.shape) m->as.map.sealed = 1;
}

static void map_set_value(PValue *m, PValue *key, PValue *value) {
    if (!m || tagof(m) != V_MAP) return;
    if (!key) key = p_nil();
    if (tagof(key) == V_REF) key = cell_get_borrowed(key->as.reference.cell);
    if (tagof(key) == V_NIL) { raise_error(P_ERR_TYPE, "nil cannot be a map key"); return; }
    /* A shaped map that gains a key outside its hidden class (or a non-string
       key) is no longer record-shaped; drop the cache so later reads fall back
       to the generic path. Value updates to existing keys keep the shape. */
    if (m->as.map.shape) {
        const char *ks = (tagof(key) == V_STRING) ? string_data(key) : NULL;
        if (!ks || shape_slot(m->as.map.shape, ks) < 0) {
            m->as.map.sealed = 0; /* a sealed record that gains a key is no longer sealed */
            record_invalidate(m);
        }
    }
    value = value ? value : p_nil();
    if (tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    check_not_frozen(m); /* before P_LOCK: raising must not strand the lock */
    P_LOCK(valueMutex);
    if (m->as.map.viewEnv) {
        if (tagof(key) != V_STRING) {
            P_UNLOCK(valueMutex);
            raise_error(P_ERR_TYPE, "globals keys must be strings");
            return;
        }
        char *name = copy_cstr(string_data(key));
        P_UNLOCK(valueMutex);
        env_store(m->as.map.viewEnv, name, value, 0, 0);
        free(name);
        return;
    }
    Entry *e = map_find_key(m, key);
    if (e) {
        PValue *old = e->value;
        e->value = ref_or_borrow(value);
        m->as.map.gen++;
        P_UNLOCK(valueMutex);
        if (old) ref_or_release(old);
        return;
    }
    e = pool_get_mapentry();
    e->keyValue = ref_or_borrow(key);
    e->value = ref_or_borrow(value);
    e->hash = m->mapBuckets ? value_hash(key, VALUE_HASH_MAX_DEPTH) : 0;
    map_link_entry(m, e);
    P_UNLOCK(valueMutex);
}
static void map_set_string(PValue *m, const char *key, PValue *value) {
    if (!m || tagof(m) != V_MAP) return;
    if (!key) key = "";
    check_not_frozen(m);
    if (m->as.map.viewEnv) { env_store(m->as.map.viewEnv, key, value, 0, 0); return; }
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    value = value ? value : p_nil();
    profile_add(&profMapFindString, 1);
    P_LOCK(valueMutex);
    if (m->as.map.shape) {
        int64_t slot = shape_slot(m->as.map.shape, key);
        if (slot >= 0) {
            Entry *e = m->as.map.slots[slot];
            if (e) {
                PValue *old = e->value;
                e->value = ref_or_borrow(value);
                m->as.map.gen++;
                P_UNLOCK(valueMutex);
                if (old) ref_or_release(old);
                return;
            }
        }
        record_invalidate(m);
    }
    int64_t len = (int64_t)strlen(key);
    unsigned long long h = 0;
    Entry *e = NULL;
    if (m->mapBuckets) {
        profile_add(&profHashStrCompute, 1);
        h = hash_bytes(key, len) ^ 0x535452ULL;
        for (Entry *cur = m->mapBuckets[h & (m->mapBucketCount - 1)]; cur; cur = cur->hashNext) {
            PValue *kv = cur->keyValue;
            if (cur->hash == h && kv && tagof(kv) == V_STRING && kv->as.string.len == len &&
                memcmp(kv->as.string.data, key, (size_t)len) == 0) { e = cur; break; }
        }
    } else {
        for (Entry *cur = m->as.map.first; cur; cur = cur->next) {
            PValue *kv = cur->keyValue;
            if (kv && tagof(kv) == V_STRING && kv->as.string.len == len &&
                memcmp(kv->as.string.data, key, (size_t)len) == 0) { e = cur; break; }
        }
    }
    if (e) {
        PValue *old = e->value;
        e->value = ref_or_borrow(value);
        m->as.map.gen++;
        P_UNLOCK(valueMutex);
        if (old) ref_or_release(old);
        return;
    }
    PValue *k = raw_string(key);
    if (m->mapBuckets) { k->as.string.strHash = h; k->as.string.strHashReady = 1; }
    e = pool_get_mapentry();
    e->keyValue = k; /* transfer the fresh owned string to the entry */
    e->value = ref_or_borrow(value);
    e->hash = h;
    map_link_entry(m, e);
    P_UNLOCK(valueMutex);
}

/* Mutation guard for deep-frozen const values. Raises (never returns) so
   callers can check before taking locks or touching storage. Fresh
   internal containers are never frozen, so internal construction paths
   (error maps, copies, merges, sort output) are unaffected. */
static void check_not_frozen(PValue *v) {
    if (v && v->frozen) raise_error(P_ERR_TYPE, "cannot mutate a const value");
}

/* ============================ lists ============================ */
static void list_reserve_values(PValue *list) {
    if (list->as.list.len < list->as.list.cap) return;
    size_t cap = list->as.list.cap ? list->as.list.cap * 2 : 4;
    PValue **items = (PValue **)xmalloc(cap * sizeof(PValue *));
    if (list->as.list.len) memcpy(items, list->as.list.items, list->as.list.len * sizeof(PValue *));
    free(list->as.list.items);
    list->as.list.items = items;
    list->as.list.cap = cap;
}
static void list_reserve_ints(PValue *list) {
    if (list->as.list.len < list->as.list.cap) return;
    size_t cap = list->as.list.cap ? list->as.list.cap * 2 : 4;
    int w = list->as.list.width ? list->as.list.width : 8;
    list->as.list.width = w;
    long long *items = (long long *)xmalloc(cap * (size_t)w);
    if (list->as.list.len) memcpy(items, list->as.list.intItems, list->as.list.len * (size_t)w);
    free(list->as.list.intItems);
    list->as.list.intItems = items;
    list->as.list.cap = cap;
}
static void list_ensure_width(PValue *list, long long v) {
    int want = (v >= -128 && v <= 127) ? 1 : (v >= -32768 && v <= 32767) ? 2 :
               (v >= INT32_MIN && v <= INT32_MAX) ? 4 : 8;
    int have = list->as.list.width;
    if (have == 0) { list->as.list.width = want; return; }
    if (want <= have) return;
    if (!list->as.list.cap) { list->as.list.width = want; return; }
    void *na = xmalloc(list->as.list.cap * (size_t)want);
    for (size_t i = 0; i < list->as.list.len; ++i) {
        long long val = 0;
        switch (have) {
            case 1: val = ((int8_t *)list->as.list.intItems)[i]; break;
            case 2: val = ((int16_t *)list->as.list.intItems)[i]; break;
            case 4: val = ((int32_t *)list->as.list.intItems)[i]; break;
            default: val = ((int64_t *)list->as.list.intItems)[i]; break;
        }
        switch (want) {
            case 1: ((int8_t *)na)[i] = (int8_t)val; break;
            case 2: ((int16_t *)na)[i] = (int16_t)val; break;
            case 4: ((int32_t *)na)[i] = (int32_t)val; break;
            default: ((int64_t *)na)[i] = (int64_t)val; break;
        }
    }
    free(list->as.list.intItems);
    list->as.list.intItems = (long long *)na;
    list->as.list.width = want;
}
static long long list_load_int(PValue *list, size_t idx) {
    switch (list->as.list.width) {
        case 1: return ((int8_t *)list->as.list.intItems)[idx];
        case 2: return ((int16_t *)list->as.list.intItems)[idx];
        case 4: return ((int32_t *)list->as.list.intItems)[idx];
        default: return ((int64_t *)list->as.list.intItems)[idx];
    }
}
static void list_store_int(PValue *list, size_t idx, long long v) {
    switch (list->as.list.width) {
        case 1: ((int8_t *)list->as.list.intItems)[idx] = (int8_t)v; break;
        case 2: ((int16_t *)list->as.list.intItems)[idx] = (int16_t)v; break;
        case 4: ((int32_t *)list->as.list.intItems)[idx] = (int32_t)v; break;
        default: ((int64_t *)list->as.list.intItems)[idx] = (int64_t)v; break;
    }
}
static double list_load_float(PValue *list, size_t idx) { return ((double *)list->as.list.intItems)[idx]; }
static void list_store_float(PValue *list, size_t idx, double value) { ((double *)list->as.list.intItems)[idx] = value; }
static PValue *list_packed_value(PValue *list, size_t idx) {
    switch(list->as.list.storageKind) {
        case P_LIST_INT: return raw_int(list_load_int(list, idx));
        case P_LIST_BOOL: return p_bool(list_load_int(list, idx) != 0);
        case P_LIST_FLOAT: return p_float(list_load_float(list, idx));
        default: return p_nil();
    }
}
static void list_specialize_empty(PValue *list, int kind) {
    if (list->as.list.len != 0) return;
    free(list->as.list.intItems);
    list->as.list.intItems = NULL;
    list->as.list.cap = 0;
    list->as.list.storageKind = kind;
    list->as.list.width = kind == P_LIST_BOOL ? 1 : kind == P_LIST_FLOAT ? 8 : 0;
}
static void list_promote(PValue *list) {
    if (!list->as.list.storageKind) return;
    PValue **items = list->as.list.cap ? (PValue **)xmalloc(list->as.list.cap * sizeof(PValue *)) : NULL;
    for (size_t i = 0; i < list->as.list.len; ++i)
        items[i] = list_packed_value(list, i); /* owned by the list */
    free(list->as.list.intItems);
    list->as.list.intItems = NULL;
    list->as.list.items = items;
    list->as.list.storageKind = 0;
    list->as.list.width = 0;
}
static void list_add_impl(PValue *list, PValue *value) {
    if (!list || tagof(list) != V_LIST) { raise_error(P_ERR_TYPE, "add expects a list"); return; }
    check_not_frozen(list);
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    value = value ? value : p_nil();
    P_LOCK(valueMutex);
    if (list->as.list.storageKind == P_LIST_INT && list->as.list.len == 0 && tagof(value) == V_BOOL)
        list_specialize_empty(list, P_LIST_BOOL);
    else if (list->as.list.storageKind == P_LIST_INT && list->as.list.len == 0 && tagof(value) == V_FLOAT)
        list_specialize_empty(list, P_LIST_FLOAT);
    if (list->as.list.storageKind == P_LIST_INT && p_is_int(value)) {
        list_ensure_width(list, integer(value));
        list_reserve_ints(list);
        list_store_int(list, list->as.list.len, integer(value));
        list->as.list.len++;
    } else if(list->as.list.storageKind == P_LIST_BOOL && tagof(value) == V_BOOL) {
        list_reserve_ints(list); list_store_int(list,list->as.list.len,value->as.boolean!=0); list->as.list.len++;
    } else if(list->as.list.storageKind == P_LIST_FLOAT && tagof(value) == V_FLOAT) {
        list_reserve_ints(list); list_store_float(list,list->as.list.len,value->as.real); list->as.list.len++;
    } else {
        list_promote(list);
        list_reserve_values(list);
        list->as.list.items[list->as.list.len++] = ref_or_borrow(value);
    }
    P_UNLOCK(valueMutex);
}
/* Append a raw integer element without boxing it. */
static void list_add_long(PValue *list, long long v) {
    if (!list || tagof(list) != V_LIST) return;
    check_not_frozen(list);
    P_LOCK(valueMutex);
    if (list->as.list.storageKind == P_LIST_INT) {
        list_ensure_width(list, v);
        list_reserve_ints(list);
        list_store_int(list, list->as.list.len, v);
        list->as.list.len++;
    } else {
        list_promote(list);
        list_reserve_values(list);
        list->as.list.items[list->as.list.len++] = raw_int(v);
    }
    P_UNLOCK(valueMutex);
}
void p_list_add(PValue *list, PValue *value) { list_add_impl(list, value); }
PValue *p_list_push_int(PValue *list, long long value) {
    if (!list || tagof(list) != V_LIST) { raise_error(P_ERR_TYPE, "add expects a list"); return p_nil(); }
    check_not_frozen(list);
    P_LOCK(valueMutex);
    if (list->as.list.storageKind == P_LIST_INT) {
        list_ensure_width(list, value);
        list_reserve_ints(list);
        list_store_int(list, list->as.list.len, value);
        list->as.list.len++;
    } else {
        list_promote(list);
        list_reserve_values(list);
        list->as.list.items[list->as.list.len++] = raw_int(value);
    }
    P_UNLOCK(valueMutex);
    return p_nil();
}
/* Owned, unregistered element (immortal nil when out of range). */
static PValue *list_get_fresh(PValue *l, long long i) {
    if (!l || tagof(l) != V_LIST) return p_nil();
    P_LOCK(valueMutex);
    if (i < 1 || (size_t)i > l->as.list.len) { P_UNLOCK(valueMutex); return p_nil(); }
    PValue *v;
    if (l->as.list.storageKind) {
        PValue *packed = list_packed_value(l, (size_t)i - 1);
        P_UNLOCK(valueMutex);
        return packed;
    }
    v = l->as.list.items[i - 1];
    if (v) ref_or_borrow(v);
    P_UNLOCK(valueMutex);
    return v ? v : p_nil();
}
PValue *p_list_pop(PValue *list) {
    if (!list || tagof(list) != V_LIST) return p_nil();
    check_not_frozen(list);
    P_LOCK(valueMutex);
    if (!list->as.list.len) { P_UNLOCK(valueMutex); return p_nil(); }
    size_t last = list->as.list.len;
    if (list->as.list.storageKind) {
        PValue *packed = list_packed_value(list, last - 1);
        list->as.list.len--;
        P_UNLOCK(valueMutex);
        return own(packed);
    }
    PValue *v = list->as.list.items[last - 1];
    list->as.list.items[last - 1] = NULL;
    list->as.list.len--;
    P_UNLOCK(valueMutex);
    /* ownership of the popped element transfers to the caller */
    return own(v ? v : p_nil());
}
static void list_remove_at(PValue *l, long long index) {
    if (!l || tagof(l) != V_LIST) return;
    check_not_frozen(l);
    P_LOCK(valueMutex);
    if (index < 1 || (size_t)index > l->as.list.len) { P_UNLOCK(valueMutex); return; }
    size_t at = (size_t)index - 1, n = l->as.list.len - 1;
    if (l->as.list.storageKind) {
        int w = l->as.list.width;
        if (w && at < n)
            memmove((char *)l->as.list.intItems + at * (size_t)w,
                    (const char *)l->as.list.intItems + (at + 1) * (size_t)w,
                    (n - at) * (size_t)w);
        l->as.list.len = n;
        P_UNLOCK(valueMutex);
        return;
    }
    PValue *removed = l->as.list.items[at];
    for (size_t i = at; i < n; i++) l->as.list.items[i] = l->as.list.items[i + 1];
    l->as.list.items[n] = NULL;
    l->as.list.len = n;
    P_UNLOCK(valueMutex);
    if (removed) ref_or_release(removed);
}

/* ============================ indexing / fields ============================ */
/* Owned, unregistered map/list/string element. */
static PValue *index_fresh(PValue *c, PValue *key) {
    if (!c) return p_nil();
    if (tagof(c) == V_REF) c = cell_get_borrowed(c->as.reference.cell);
    if (key && tagof(key) == V_REF) key = cell_get_borrowed(key->as.reference.cell);
    switch (tagof(c)) {
        case V_LIST: return list_get_fresh(c, integer(key));
        case V_MAP: {
            if (c->as.map.viewEnv) {
                if (!key || tagof(key) != V_STRING) return p_nil();
                char *name = copy_cstr(string_data(key));
                PValue *v = env_get_borrowed(c->as.map.viewEnv, name);
                free(name);
                return ref_or_borrow(v ? v : p_nil());
            }
            P_LOCK(valueMutex);
            Entry *e = (c->as.map.shape && key && tagof(key) == V_STRING ? record_get_entry(c, string_data(key)) : map_find_key(c, key));
            PValue *v = e ? ref_or_borrow(e->value) : NULL;
            P_UNLOCK(valueMutex);
            if (v) return v;
            if (key && tagof(key) == V_STRING) {
                int id = meta_registrar_id(string_data(key));
                if (id >= 0) return meta_make_registrar(c, id);
            }
            if (meta_hook_of(c, P_META_INDEX)) {
                PValue *args[2] = {c, key};
                PValue *r = meta_invoke_guarded(c, P_META_INDEX, args, 2);
                return r ? r : p_nil();
            }
            return p_nil();
        }
        case V_STRING: {
            long long i = integer(key);
            int64_t n = string_size(c);
            if (i < 1 || i > n) return p_nil();
            char b[2] = { c->as.string.data[i - 1], 0 };
            return raw_string_len(b, 1);
        }
        case V_MODULE: {
            if (!key || tagof(key) != V_STRING) { raise_error(P_ERR_TYPE, "module indices must be strings"); return p_nil(); }
            return module_get_fresh(c, string_data(key));
        }
        default: return p_nil();
    }
}
PValue *p_index(PValue *c, PValue *key) {
    profile_add(&profCallIndex, 1);
    return own(index_fresh(c, key));
}

/* True (1) when container[key] is absent/nil, without boxing the looked-up
   value. Existing nil entries and metatable equality/index hooks retain the
   ordinary indexed comparison semantics. */
long long p_index_is_nil(PValue *c, PValue *key) {
    PValue *container = p_deref(c), *k = p_deref(key);
    if (!container) return 1;
    if (!p_locks_active) {
        switch (tagof(container)) {
            case V_LIST: {
                long long i = integer(k);
                if (i < 1 || i > (long long)container->as.list.len) return 1;
                if (container->as.list.storageKind) return 0;
                PValue *v = p_deref(container->as.list.items[i - 1]);
                if (!meta_hook_of(v, P_META_EQUAL)) return tagof(v) == V_NIL;
                break;
            }
            case V_MAP: {
                if (container->as.map.viewEnv || container->meta) break;
                Entry *e = container->as.map.shape && tagof(k) == V_STRING
                    ? record_get_entry(container, string_data(k)) : map_find_key(container, k);
                if (!e) return 1;
                PValue *v = p_deref(e->value);
                if (!meta_hook_of(v, P_META_EQUAL)) return tagof(v) == V_NIL;
                break;
            }
            case V_STRING: {
                long long i = integer(k);
                return (i < 1 || i > string_size(container)) ? 1 : 0;
            }
            case V_MODULE: break;
            default: return 1;
        }
    }
    PValue *v = index_fresh(c, key);
    long long result = p_truthy(p_cmp(v, p_nil(), 0));
    ref_or_release(v);
    return result;
}
/* Truthiness of a list element at a proven-native 1-based index, returned as a
   raw 0/1 without boxing the element into a PValue. For integer/bool packed
   lists (the common case behind `if list[i]`) the packed int is loaded and
   compared to zero inline; every other container/type falls back to the
   ordinary boxed lookup + p_truthy. Single-threaded-only (mirrors the other
   guarded fast paths). */
long long p_index_int_truthy(PValue *c, long long key) {
    PValue *container = p_deref(c);
    if (container && tagof(container) == V_LIST &&
        (container->as.list.storageKind == P_LIST_INT ||
         container->as.list.storageKind == P_LIST_BOOL) && !p_locks_active) {
        long long idx0 = key - 1;
        if (idx0 >= 0 && idx0 < (long long)container->as.list.len)
            return list_load_int(container, (size_t)idx0) != 0;
        return 0;
    }
    return p_truthy(p_index_int(c, key));
}

/* Same result as p_index(c, p_int(key)) without boxing the key on the list
   path (the overwhelmingly common case for a proven-integer index). All
   other containers keep the generic boxed-key semantics. */
PValue *p_index_int(PValue *c, long long key) {

    profile_add(&profCallIndexInt, 1);    PValue *container = p_deref(c);
    if (container && tagof(container) == V_LIST) return own(list_get_fresh(container, key));
    PValue *boxed = raw_int(key);
    PValue *result = index_fresh(c, boxed);
    ref_or_release(boxed);
    return own(result);
}
PValue *p_index_string(PValue *c, const char *key) {

    profile_add(&profCallIndexStr, 1);    if (!c) return p_nil();
    if (tagof(c) == V_MAP) {
        if (c->as.map.viewEnv) return p_env_get(c->as.map.viewEnv, key);
        P_LOCK(valueMutex);
        Entry *e = (c->as.map.shape ? record_get_entry(c, key) : map_find_string(c, key));
        PValue *v = e ? ref_or_borrow(e->value) : NULL;
        P_UNLOCK(valueMutex);
        if (!v) {
            int id = meta_registrar_id(key);
            if (id >= 0) return own(meta_make_registrar(c, id));
            if (meta_hook_of(c, P_META_INDEX)) {
                PValue *boxed = own(raw_string(key ? key : ""));
                PValue *args[2] = {c, boxed};
                PValue *r = meta_invoke_guarded(c, P_META_INDEX, args, 2);
                return r ? own(r) : p_nil();
            }
            return p_nil();
        }
        return own(v);
    }
    if (tagof(c) == V_MODULE) return own(module_get_fresh(c, key));
    if (tagof(c) == V_LIST) {
        long long i = (long long)strtod(key, NULL);
        return own(list_get_fresh(c, i));
    }
    if (tagof(c) == V_STRING) {
        long long i = (long long)strtod(key, NULL);
        int64_t n = string_size(c);
        if (i < 1 || i > n) return p_nil();
        char b[2] = { c->as.string.data[i - 1], 0 };
        return own(raw_string_len(b, 1));
    }
    return p_nil();
}
PValue *p_map_get_string_unlocked(PValue *map, const char *key) {
    if (!map || tagof(map) != V_MAP) return p_nil();
    if (map->as.map.viewEnv) return own(ref_or_borrow(env_get_borrowed(map->as.map.viewEnv, key)));
    Entry *entry = map_find_string(map, key);
    return entry ? own(ref_or_borrow(entry->value)) : p_nil();
}
/* Owned, unregistered field. `.count` denotes the live size on lists, maps
   and strings (a map entry named "count" is not reachable as a field). */
static PValue *field_fresh(PValue *c, const char *key) {
    if (!c) return p_nil();
    if (tagof(c) == V_REF) c = cell_get_borrowed(c->as.reference.cell);
    if (!strcmp(key, "count") && (tagof(c) == V_LIST || tagof(c) == V_MAP || tagof(c) == V_STRING)) {
        long long n = 0;
        if (tagof(c) == V_LIST) { P_LOCK(valueMutex); n = (long long)c->as.list.len; P_UNLOCK(valueMutex); }
        else if (tagof(c) == V_MAP) { n = c->as.map.viewEnv ? env_visible_count(c->as.map.viewEnv) : p_count(c); }
        else n = string_size(c);
        return raw_int(n);
    }
    if (tagof(c) == V_MAP) {
        if (c->as.map.viewEnv) {
            PValue *v = env_get_borrowed(c->as.map.viewEnv, key);
            return ref_or_borrow(v ? v : p_nil());
        }
        P_LOCK(valueMutex);
        Entry *e = (c->as.map.shape ? record_get_entry(c, key) : map_find_string(c, key));
        PValue *v = e ? ref_or_borrow(e->value) : NULL;
        P_UNLOCK(valueMutex);
        if (v) return v;
        int id = meta_registrar_id(key);
        if (id >= 0) return meta_make_registrar(c, id);
        if (meta_hook_of(c, P_META_INDEX)) {
            PValue *boxed = own(raw_string(key ? key : ""));
            PValue *args[2] = {c, boxed};
            PValue *r = meta_invoke_guarded(c, P_META_INDEX, args, 2);
            return r ? r : p_nil();
        }
        return p_nil();
    }
    if (tagof(c) == V_MODULE) return module_get_fresh(c, key);
    return p_nil();
}
PValue *p_field(PValue *c, const char *key) {
    profile_add(&profCallField, 1);
    return own(field_fresh(c, key));
}

void p_index_set(PValue *c, PValue *key, PValue *value) {

    profile_add(&profCallIndexSet, 1);    if (!c) return;
    if (tagof(c) == V_REF) c = cell_get_borrowed(c->as.reference.cell);
    if (key && tagof(key) == V_REF) key = cell_get_borrowed(key->as.reference.cell);
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    if (tagof(c) == V_LIST || tagof(c) == V_MAP || tagof(c) == V_STRING) check_not_frozen(c);
    if (tagof(c) == V_MODULE) {
        if (!key || tagof(key) != V_STRING) { raise_error(P_ERR_TYPE, "module indices must be strings"); return; }
        module_set(c, string_data(key), value);
        return;
    }
    if (tagof(c) == V_MAP) {
        if (meta_has_write_hooks(c)) { meta_map_set(c, key, value); return; }
        map_set_value(c, key, value);
        return;
    }
    if (tagof(c) == V_STRING) {
        long long i = integer(key);
        PValue *ch = value ? to_string_fresh(value) : raw_string("");
        int64_t n = string_size(c);
        if (i < 1 || i > n) { ref_or_release(ch); raise_error(P_ERR_INDEX, "string index out of range"); return; }
        P_LOCK(valueMutex);
        c->as.string.data[i - 1] = string_size(ch) ? ch->as.string.data[0] : '\0';
        P_UNLOCK(valueMutex);
        ref_or_release(ch);
        return;
    }
    if (tagof(c) == V_LIST) {
        long long i = integer(key);
        value = value ? value : p_nil();
        P_LOCK(valueMutex);
        if (i == (long long)c->as.list.len + 1) {
            P_UNLOCK(valueMutex);
            list_add_impl(c, value);
            return;
        }
        if (i < 1 || (size_t)i > c->as.list.len) {
            P_UNLOCK(valueMutex);
            raise_error(P_ERR_INDEX, "list index out of range");
            return;
        }
        if ((c->as.list.storageKind == P_LIST_INT && p_is_int(value)) ||
            (c->as.list.storageKind == P_LIST_BOOL && tagof(value) == V_BOOL) ||
            (c->as.list.storageKind == P_LIST_FLOAT && tagof(value) == V_FLOAT)) {
            if(c->as.list.storageKind==P_LIST_INT){list_ensure_width(c,integer(value));list_store_int(c,(size_t)i-1,integer(value));}
            else if(c->as.list.storageKind==P_LIST_BOOL)list_store_int(c,(size_t)i-1,value->as.boolean!=0);
            else list_store_float(c,(size_t)i-1,value->as.real);
            P_UNLOCK(valueMutex);
            return;
        }
        list_promote(c);
        PValue *old = c->as.list.items[i - 1];
        c->as.list.items[i - 1] = ref_or_borrow(value);
        P_UNLOCK(valueMutex);
        if (old) ref_or_release(old);
        return;
    }
    raise_error(P_ERR_TYPE, "indexed assignment expects list, map or string");
}
/* Same semantics as p_index_set(c, p_int(key), p_int(value)) without boxing
   either operand on the list path. Non-list containers keep the generic
   boxed behaviour via p_index_set itself. */
void p_index_set_int(PValue *c, long long key, long long value) {

    profile_add(&profCallIndexSetInt, 1);    if (!c) return;
    PValue *container = p_deref(c);
    if (container && tagof(container) == V_LIST) {
        check_not_frozen(container);
        P_LOCK(valueMutex);
        if (key == (long long)container->as.list.len + 1) {
            P_UNLOCK(valueMutex);
            list_add_long(container, value);
            return;
        }
        if (key < 1 || (size_t)key > container->as.list.len) {
            P_UNLOCK(valueMutex);
            raise_error(P_ERR_INDEX, "list index out of range");
            return;
        }
        if (container->as.list.storageKind == P_LIST_INT) {
            list_ensure_width(container, value);
            list_store_int(container, (size_t)key - 1, value);
            P_UNLOCK(valueMutex);
            return;
        }
        list_promote(container);
        PValue *boxed = raw_int(value);
        PValue *old = container->as.list.items[key - 1];
        container->as.list.items[key - 1] = boxed; /* owned by the list */
        P_UNLOCK(valueMutex);
        if (old) ref_or_release(old);
        return;
    }
    PValue *boxedKey = raw_int(key);
    PValue *boxedValue = raw_int(value);
    p_index_set(c, boxedKey, boxedValue);
    ref_or_release(boxedKey);
    ref_or_release(boxedValue);
}
void p_index_set_bool(PValue *c, long long key, long long value) {
    PValue *container = p_deref(c);
    if (container && tagof(container) == V_LIST) {
        check_not_frozen(container);
        P_LOCK(valueMutex);
        if (key == (long long)container->as.list.len + 1) {
            P_UNLOCK(valueMutex);
            list_add_impl(container, p_bool(value));
            return;
        }
        if (key < 1 || (size_t)key > container->as.list.len) {
            P_UNLOCK(valueMutex);
            raise_error(P_ERR_INDEX, "list index out of range");
            return;
        }
        if (container->as.list.storageKind == P_LIST_BOOL) {
            list_store_int(container, (size_t)key - 1, value != 0);
            P_UNLOCK(valueMutex);
            return;
        }
        P_UNLOCK(valueMutex);
    }
    PValue *boxedKey = raw_int(key);
    p_index_set(c, boxedKey, p_bool(value));
    ref_or_release(boxedKey);
}
void p_index_set_string(PValue *c, const char *key, PValue *value) {

    profile_add(&profCallIndexSetStr, 1);    if (!c) return;
    if (tagof(c) == V_REF) c = cell_get_borrowed(c->as.reference.cell);
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    if (c && tagof(c) == V_MAP && key) {
        check_not_frozen(c);
        if (c->as.map.viewEnv) { env_store(c->as.map.viewEnv, key, value, 0, 1); return; }
        if (meta_has_write_hooks(c)) {
            PValue *boxedKey = own(raw_string(key ? key : ""));
            p_index_set(c, boxedKey, value);
            return;
        }
        map_set_string(c, key, value);
        return;
    }
    PValue *boxedKey = raw_string(key ? key : "");
    p_index_set(c, boxedKey, value);
    ref_or_release(boxedKey);
}
/* A tagged integer has no object/aliases to mutate: replace the entry's
   pointer. Solely owned heap integers can still be updated in place. For a
   shared heap integer, replace instead of modifying any alias. The entry and
   generation stay stable, so constant-key caches continue to see the update. */
static int map_entry_add_int(Entry *entry, long long delta, int64_t subtract) {
    if (!entry || !entry->value || !p_is_int(entry->value)) return 0;
    PValue *old = entry->value;
    unsigned long long result = (unsigned long long)integer(old) +
        (subtract ? 0ULL - (unsigned long long)delta : (unsigned long long)delta);
    if (p_value_is_tagged_int(old)) {
        entry->value = raw_int((long long)result);
        return 1;
    }
    if (old->rc == 1 && !old->frozen) {
        old->as.integer = (long long)result;
        return 1;
    }
    if (old->rc > 1) {
        entry->value = raw_int((long long)result);
        ref_or_release(old);
        return 1;
    }
    return 0;
}
void p_index_add_string(PValue *container, const char *key, PValue *delta, int64_t subtract) {
    if (!p_locks_active && container && key) {
        PValue *c = p_deref(container);
        PValue *d = p_deref(delta);
        if (c && tagof(c) == V_MAP && !c->as.map.viewEnv && !c->frozen && !c->meta && d && p_is_int(d)) {
            P_LOCK(valueMutex);
            Entry *entry = c->as.map.shape ? record_get_entry(c, key) : map_find_string(c, key);
            if (map_entry_add_int(entry, integer(d), subtract)) {
                P_UNLOCK(valueMutex);
                return;
            }
            P_UNLOCK(valueMutex);
        }
    }
    /* Generic fallback: exactly the sequence the compiler used to emit
       (read, add/subtract, store), with temporaries registered on the
       resource stack for the enclosing scope to release. */
    PValue *old = p_index_string(container, key);
    PValue *result = subtract ? p_sub(old, delta) : p_add(old, delta);
    p_index_set_string(container, key, result);
}
void p_index_add_string_len(PValue *container, const char *key, PValue *value, int64_t subtract) {
    long long len = p_count(value);
    if (!p_locks_active && container && key) {
        PValue *c = p_deref(container);
        if (c && tagof(c) == V_MAP && !c->as.map.viewEnv && !c->frozen && !c->meta) {
            P_LOCK(valueMutex);
            Entry *entry = c->as.map.shape ? record_get_entry(c, key) : map_find_string(c, key);
            if (map_entry_add_int(entry, len, subtract)) {
                P_UNLOCK(valueMutex);
                return;
            }
            P_UNLOCK(valueMutex);
        }
    }
    /* Generic fallback: same read-add-store sequence as the compiler's
       len() + fused-add lowering, with the length boxed only here. */
    PValue *boxedLen = raw_int(len);
    PValue *old = p_index_string(container, key);
    PValue *result = subtract ? p_sub(old, boxedLen) : p_add(old, boxedLen);
    ref_or_release(boxedLen);
    p_index_set_string(container, key, result);
}
/* Fused `container[key] += delta` (or -= when subtract != 0) for a runtime
   PValue key. A plain map can update its existing integer entry with one
   lookup, including tagged small integers; aliases remain immutable. */
void p_index_add(PValue *container, PValue *key, long long delta, int64_t subtract) {
    if (!p_locks_active && container && key) {
        PValue *c = p_deref(container);
        PValue *k = p_deref(key);
        if (c && tagof(c) == V_MAP && !c->as.map.viewEnv && !c->frozen && !c->meta && k && tagof(k) != V_NIL) {
            P_LOCK(valueMutex);
            Entry *entry = c->as.map.shape && tagof(k) == V_STRING
                ? record_get_entry(c, string_data(k)) : map_find_key(c, k);
            if (map_entry_add_int(entry, delta, subtract)) {
                P_UNLOCK(valueMutex);
                return;
            }
            P_UNLOCK(valueMutex);
        }
    }
    PValue *old = p_index(container, key);
    PValue *boxed = raw_int(delta);
    PValue *result = subtract ? p_sub(old, boxed) : p_add(old, boxed);
    ref_or_release(boxed);
    p_index_set(container, key, result);
}
void p_field_set(PValue *c, const char *key, PValue *value) {
    if (value && tagof(value) == V_REF) value = cell_get_borrowed(value->as.reference.cell);
    if (c && tagof(c) == V_MODULE) { module_set(c, key, value); return; }
    if (!c || tagof(c) != V_MAP) { raise_error(P_ERR_TYPE, "field assignment expects a map"); return; }
    check_not_frozen(c);
    if (c->as.map.viewEnv) {
        env_store(c->as.map.viewEnv, key, value, 0, 0);
        return;
    }
    if (meta_has_write_hooks(c)) {
        PValue *boxedKey = own(raw_string(key ? key : ""));
        p_index_set(c, boxedKey, value);
        return;
    }
    map_set_string(c, key, value);
}

/* ============================ methods ============================ */
PValue *p_method(PValue *r, const char *name, int64_t argc, PValue **argv) {
    PValue *recv = p_deref(r);
    if (!recv) { raise_error(P_ERR_TYPE, "method on nil"); return p_nil(); }
    if (tagof(recv) == V_MODULE) {
        /* A module export with this name is callable through dot syntax. */
        PValue *member = module_find_borrowed(recv, name);
        if (member && tagof(member) == V_FUNCTION) return p_call(member, argc, argv);
        if (!member && !strcmp(name, "copy")) return own(ref_or_borrow(recv));
        if (!member) { module_no_export(recv, name); return p_nil(); }
        char msg[256];
        snprintf(msg, sizeof msg, "module export '%s' is not a function", name);
        raise_error(P_ERR_TYPE, msg);
        return p_nil();
    }
    if (tagof(recv) == V_MAP && !recv->as.map.viewEnv) {
        /* A map entry with this name is callable through dot syntax before
           any built-in method is considered. */
        P_LOCK(valueMutex);
        Entry *hit = map_find_string(recv, name);
        PValue *member = hit ? ref_or_borrow(hit->value) : NULL;
        P_UNLOCK(valueMutex);
        if (member) {
            if (tagof(member) == V_FUNCTION) {
                PValue *res = p_call(member, argc, argv);
                ref_or_release(member);
                return res;
            }
            ref_or_release(member);
            if (!strcmp(name, "copy")) return own(copy_entry(recv));
        }
    }
    if (!strcmp(name, "copy")) return own(copy_entry(recv));
    if (tagof(recv) == V_LIST) {
        if (!strcmp(name, "add") || !strcmp(name, "append")) {
            if (argc > 0) list_add_impl(recv, argv[0]);
            return own(ref_or_borrow(recv));
        }
        if (!strcmp(name, "insert")) {
            check_not_frozen(recv);
            if (argc >= 2) {
                long long i = integer(argv[0]);
                if (i < 1) i = 1;
                if ((size_t)i > recv->as.list.len + 1) i = (long long)recv->as.list.len + 1;
                PValue *v = p_deref(argv[1]);
                v = v ? v : p_nil();
                P_LOCK(valueMutex);
                if(recv->as.list.storageKind==P_LIST_INT&&recv->as.list.len==0&&tagof(v) == V_BOOL)list_specialize_empty(recv,P_LIST_BOOL);
                else if(recv->as.list.storageKind==P_LIST_INT&&recv->as.list.len==0&&tagof(v) == V_FLOAT)list_specialize_empty(recv,P_LIST_FLOAT);
                int packedMatch=(recv->as.list.storageKind==P_LIST_INT&&p_is_int(v))||(recv->as.list.storageKind==P_LIST_BOOL&&tagof(v) == V_BOOL)||(recv->as.list.storageKind==P_LIST_FLOAT&&tagof(v) == V_FLOAT);
                if (packedMatch) {
                    if(recv->as.list.storageKind==P_LIST_INT)list_ensure_width(recv,integer(v));
                    list_reserve_ints(recv);
                    size_t n = recv->as.list.len;
                    for (size_t j = n; j + 1 > (size_t)i; j--) {
                        if(recv->as.list.storageKind==P_LIST_FLOAT)list_store_float(recv,j,list_load_float(recv,j-1));
                        else list_store_int(recv,j,list_load_int(recv,j-1));
                    }
                    if(recv->as.list.storageKind==P_LIST_INT)list_store_int(recv,(size_t)i-1,integer(v));
                    else if(recv->as.list.storageKind==P_LIST_BOOL)list_store_int(recv,(size_t)i-1,v->as.boolean!=0);
                    else list_store_float(recv,(size_t)i-1,v->as.real);
                    recv->as.list.len = n + 1;
                } else {
                    list_promote(recv);
                    list_reserve_values(recv);
                    size_t n = recv->as.list.len;
                    for (size_t j = n; j + 1 > (size_t)i; j--) recv->as.list.items[j] = recv->as.list.items[j - 1];
                    recv->as.list.items[(size_t)i - 1] = ref_or_borrow(v);
                    recv->as.list.len = n + 1;
                }
                P_UNLOCK(valueMutex);
            }
            return own(ref_or_borrow(recv));
        }
        if (!strcmp(name, "removeAt")) {
            if (argc > 0) list_remove_at(recv, integer(argv[0]));
            return own(ref_or_borrow(recv));
        }
        if (!strcmp(name, "remove")) {
            if (argc > 0) {
                long long found = 0;
                PValue *arg = p_deref(argv[0]);
                P_LOCK(valueMutex);
                for (size_t i = 0; i < recv->as.list.len; i++) {
                    int match;
                    if (recv->as.list.storageKind == P_LIST_INT) {
                        match = arg && (p_is_int(arg) || tagof(arg) == V_FLOAT) && ((double)list_load_int(recv, i) == number(arg));
                    } else if(recv->as.list.storageKind==P_LIST_BOOL) {
                        match=arg&&tagof(arg) == V_BOOL&&arg->as.boolean==(list_load_int(recv,i)!=0);
                    } else if(recv->as.list.storageKind==P_LIST_FLOAT) {
                        match=arg&&(p_is_int(arg)||tagof(arg) == V_FLOAT)&&list_load_float(recv,i)==number(arg);
                    } else match = equal(recv->as.list.items[i], arg);
                    if (match) { found = (long long)i + 1; break; }
                }
                P_UNLOCK(valueMutex);
                if (found) list_remove_at(recv, found);
            }
            return own(ref_or_borrow(recv));
        }
    }
    if (tagof(recv) == V_MAP && !strcmp(name, "remove")) {
        check_not_frozen(recv);
        if (argc > 0) {
            PValue *key = p_deref(argv[0]);
            PValue *removed = map_delete_entry(recv, key);
            if (removed) ref_or_release(removed);
        }
        return own(ref_or_borrow(recv));
    }
    raise_error(P_ERR_TYPE, "unknown method");
    return p_nil();
}

/* ============================ metatables (value hooks) ============================
   A map may carry a PMeta: a fixed set of optional hook functions, bound
   per value C++-operator style (user.onAdd(fn) installs the `+` behavior
   for that one map). Operation funnels test for a hook with a single NULL
   check on the value's meta pointer, so plain maps pay nothing. Hook
   arguments are borrowed (self first); results cross the call-frame pop
   via retained references (the p_mark/p_call/p_pop pattern of the list
   builtins). Hooks fire only through the operator funnels: internal
   structural equality (map keys, list membership scans) is unaffected. */

static PValue *meta_hook_of(PValue *v, int hook) {
    if (!v || tagof(v) != V_MAP || v->as.map.viewEnv || !v->meta) return NULL;
    return v->meta->hooks[hook];
}
/* Owned, unregistered result (retained across the frame pop); the caller
   releases it when its rc >= 0. */
static PValue *meta_invoke(PValue *hook, PValue **argv, int64_t argc) {
    int64_t m = p_mark();
    PValue *r = p_call(hook, argc, argv);
    PValue *out = ref_or_borrow(r ? r : p_nil());
    p_pop(m);
    return out;
}
static void meta_hook_release(PValue *r) { if (r) ref_or_release(r); }

/* Reentrancy guard for the self-referential hooks (onIndex, onNewIndex,
   onAssign, onDelete): while one is firing for a map, nested operations
   on the same map skip it (the read/write still happens). This is the
   escape hatch that lets a hook adjust its own map — e.g. an onAssign
   counter — instead of recursing forever. State lives in the
   ThreadState and resets when an exception unwinds through
   call_guarded, so a raising hook cannot leave a map permanently muted.
   Returns a NULL result when no hook exists or reentry is blocked. */
static int meta_guard_enter(PValue *map, int hook) {
    ThreadState *st = thread_state();
    unsigned bit = 1u << hook;
    for (int i = 0; i < st->metaGuardLen; i++) {
        if (st->metaGuardMaps[i] == map) {
            if (st->metaGuardMasks[i] & bit) return 0;
            st->metaGuardMasks[i] |= bit;
            return 1;
        }
    }
    if (st->metaGuardLen >= 32) return 1; /* saturated: fire unguarded */
    st->metaGuardMaps[st->metaGuardLen] = map;
    st->metaGuardMasks[st->metaGuardLen] = bit;
    st->metaGuardLen++;
    return 1;
}
static void meta_guard_leave(PValue *map, int hook) {
    ThreadState *st = thread_state();
    unsigned bit = 1u << hook;
    for (int i = 0; i < st->metaGuardLen; i++) {
        if (st->metaGuardMaps[i] == map) {
            st->metaGuardMasks[i] &= ~bit;
            if (!st->metaGuardMasks[i]) {
                st->metaGuardLen--;
                st->metaGuardMaps[i] = st->metaGuardMaps[st->metaGuardLen];
                st->metaGuardMasks[i] = st->metaGuardMasks[st->metaGuardLen];
            }
            return;
        }
    }
}
static PValue *meta_invoke_guarded(PValue *map, int hook, PValue **argv, int64_t argc) {
    PValue *h = meta_hook_of(map, hook);
    if (!h) return NULL;
    if (!meta_guard_enter(map, hook)) return NULL;
    PValue *r = meta_invoke(h, argv, argc);
    meta_guard_leave(map, hook);
    return r;
}

static const char *const meta_hook_names[P_META_COUNT] = {
    "onIndex", "onNewIndex", "onAssign", "onDelete", "onString",
    "onAdd", "onSubtract", "onMultiply", "onDivide", "onModulo",
    "onEqual", "onCompare", "onLength", "onIterate", "onContains", "onCall"
};
int64_t p_meta_hook_id(const char *name) {
    if (!name || name[0] != 'o' || name[1] != 'n') return -1;
    for (int i = 0; i < P_META_COUNT; i++)
        if (!strcmp(name, meta_hook_names[i])) return i;
    return -1;
}
static int meta_registrar_id(const char *name) { return (int)p_meta_hook_id(name); }

void p_meta_define(PValue *map, int64_t hook, PValue *fn) {
    PValue *m = map ? p_deref(map) : NULL;
    PValue *f = fn ? p_deref(fn) : NULL;
    if (!m || tagof(m) != V_MAP || m->as.map.viewEnv) {
        raise_error(P_ERR_TYPE, "hooks can only be defined on maps");
        return;
    }
    if (hook < 0 || hook >= P_META_COUNT) {
        raise_error(P_ERR_TYPE, "unknown metatable hook");
        return;
    }
    if (f && tagof(f) != V_NIL) {
        if (tagof(f) != V_FUNCTION || f->as.function.kind != 0) {
            char msg[160];
            snprintf(msg, sizeof msg, "%s expects a plain function (or nil to clear)", meta_hook_names[hook]);
            raise_error(P_ERR_TYPE, msg);
            return;
        }
    } else f = NULL; /* nil clears the hook */
    if (!m->meta) {
        if (!f) return;
        m->meta = (PMeta *)xmalloc(sizeof(PMeta));
        memset(m->meta, 0, sizeof(PMeta));
    }
    PValue *old = m->meta->hooks[hook];
    m->meta->hooks[hook] = f ? ref_or_borrow(f) : NULL;
    if (old) ref_or_release(old);
    if (!f) {
        int any = 0;
        for (int i = 0; i < P_META_COUNT; i++) if (m->meta->hooks[i]) { any = 1; break; }
        if (!any) { free(m->meta); m->meta = NULL; }
    }
}
static PMeta *meta_clone(PMeta *src) {
    PMeta *copy = (PMeta *)xmalloc(sizeof(PMeta));
    memset(copy, 0, sizeof(PMeta));
    for (int i = 0; i < P_META_COUNT; i++)
        if (src->hooks[i]) copy->hooks[i] = ref_or_borrow(src->hooks[i]);
    return copy;
}
static int meta_has_write_hooks(PValue *v) {
    return meta_hook_of(v, P_META_NEWINDEX) != NULL || meta_hook_of(v, P_META_ASSIGN) != NULL;
}
/* Hooked map store: onNewIndex runs before the write on every store
   (new and existing keys alike; raising aborts it, so it serves as a
   validation guard), onAssign is notified after every successful store. */
static void meta_map_set(PValue *c, PValue *key, PValue *value) {
    if (!key) key = p_nil();
    if (!value) value = p_nil();
    if (meta_hook_of(c, P_META_NEWINDEX)) {
        PValue *args[3] = {c, key, value};
        meta_hook_release(meta_invoke_guarded(c, P_META_NEWINDEX, args, 3));
    }
    map_set_value(c, key, value);
    if (meta_hook_of(c, P_META_ASSIGN)) {
        PValue *args[3] = {c, key, value};
        meta_hook_release(meta_invoke_guarded(c, P_META_ASSIGN, args, 3));
    }
}
/* Removes key from m; fires onDelete before unlinking an existing entry
   (raising aborts the delete). Returns the removed value retained and
   unregistered, or the nil singleton when the key was absent. The caller
   performs the usual frozen/view checks first. */
static PValue *map_delete_entry(PValue *m, PValue *key) {
    if (m && m->as.map.shape) record_invalidate(m); /* key removal invalidates the cached shape */
    P_LOCK(valueMutex);
    Entry *e = map_find_key(m, key);
    P_UNLOCK(valueMutex);
    if (!e) return p_nil();
    if (meta_hook_of(m, P_META_DELETE)) {
        PValue *args[2] = {m, key};
        meta_hook_release(meta_invoke_guarded(m, P_META_DELETE, args, 2));
    }
    P_LOCK(valueMutex);
    Entry **link = &m->as.map.first;
    Entry *prev = NULL;
    Entry *cur = *link;
    while (cur) {
        if (equal(cur->keyValue, key)) {
            *link = cur->next;
            if (m->as.map.last == cur) m->as.map.last = prev;
            m->as.map.len--;
            m->as.map.gen++;
            map_bucket_remove(m, cur);
            PValue *removed = ref_or_borrow(cur->value);
            P_UNLOCK(valueMutex);
            ref_or_release(cur->keyValue);
            ref_or_release(cur->value);
            pool_put_mapentry(cur);
            return removed;
        }
        prev = cur;
        link = &cur->next;
        cur = *link;
    }
    P_UNLOCK(valueMutex);
    return p_nil();
}
/* `m.onAdd` when m has no such entry: a bound registrar function value.
   Calling it installs (or with nil clears) the hook and returns m. */
static PValue *bi_meta_registrar(PEnv *e, int64_t n, PValue **a) {
    PValue *self = p_deref(env_get_borrowed(e, "\001meta_self"));
    PValue *idv = env_get_borrowed(e, "\001meta_hook");
    int64_t hook = (idv && p_is_int(idv)) ? (int64_t)integer(idv) : -1;
    const char *name = (hook >= 0 && hook < P_META_COUNT) ? meta_hook_names[hook] : "on?";
    if (n < 1) {
        char msg[160];
        snprintf(msg, sizeof msg, "%s expects a handler function", name);
        raise_error(P_ERR_TYPE, msg);
        return p_nil();
    }
    if (!self || tagof(self) != V_MAP || self->as.map.viewEnv) {
        raise_error(P_ERR_TYPE, "hook registrar lost its map");
        return p_nil();
    }
    p_meta_define(self, hook, a[0]);
    return own(ref_or_borrow(self));
}
static PValue *meta_make_registrar(PValue *map, int hook) {
    PEnv *e = p_env_new(NULL);
    PValue *idv = raw_int(hook);
    p_env_define(e, "\001meta_hook", idv);
    ref_or_release(idv);
    p_env_define(e, "\001meta_self", map);
    PValue *f = raw_function(bi_meta_registrar, e, "", 1, 0);
    /* no release: p_env_new's resource-stack registration balances at the
       scope pop, and the function's retain keeps the env alive beyond it */
    return f;
}
/* onString conversion: owned, unregistered string, or NULL to use the
   default "<map>" rendering (no hook, hook returned the map itself, or
   the hook is already running for this map). */
static PValue *meta_string_or_null(PValue *v) {
    PValue *h = meta_hook_of(v, P_META_STRING);
    if (!h || v->meta->inString) return NULL;
    v->meta->inString = 1;
    PValue *args[1] = {v};
    PValue *r = meta_invoke(h, args, 1);
    v->meta->inString = 0;
    if (!r || r == v) { meta_hook_release(r); return NULL; }
    if (tagof(r) == V_STRING) return r;
    PValue *s = to_string_fresh(r);
    meta_hook_release(r);
    return s;
}
PValue *p_iter_resolve(PValue *value) {
    PValue *c = value ? p_deref(value) : NULL;
    PValue *h = meta_hook_of(c, P_META_ITERATE);
    if (!h) return value;
    PValue *args[1] = {c};
    return own(meta_invoke(h, args, 1));
}
PValue *p_contains(PValue *item, PValue *container) {
    PValue *c = container ? p_deref(container) : NULL;
    PValue *k = item ? p_deref(item) : NULL;
    if (!c || !k) return p_bool(0);
    if (tagof(c) == V_MAP && !c->as.map.viewEnv) {
        PValue *h = meta_hook_of(c, P_META_CONTAINS);
        if (h) {
            PValue *args[2] = {c, k};
            PValue *r = meta_invoke(h, args, 2);
            int t = p_truthy(r);
            meta_hook_release(r);
            return p_bool(t);
        }
        P_LOCK(valueMutex);
        int found = map_find_key(c, k) != NULL;
        P_UNLOCK(valueMutex);
        return p_bool(found);
    }
    if (tagof(c) == V_LIST) {
        P_LOCK(valueMutex);
        int found = 0;
        if (c->as.list.storageKind==P_LIST_INT) {
            if(p_is_int(k)||tagof(k) == V_FLOAT){double d=number(k);for(size_t i=0;i<c->as.list.len;i++)if((double)list_load_int(c,i)==d){found=1;break;}}
        } else if(c->as.list.storageKind==P_LIST_BOOL) {
            if(tagof(k) == V_BOOL)for(size_t i=0;i<c->as.list.len;i++)if((list_load_int(c,i)!=0)==(k->as.boolean!=0)){found=1;break;}
        } else if(c->as.list.storageKind==P_LIST_FLOAT) {
            if(p_is_int(k)||tagof(k) == V_FLOAT)for(size_t i=0;i<c->as.list.len;i++)if(list_load_float(c,i)==number(k)){found=1;break;}
        } else {
            for (size_t i = 0; i < c->as.list.len && !found; i++)
                if (equal(c->as.list.items[i], k)) found = 1;
        }
        P_UNLOCK(valueMutex);
        return p_bool(found);
    }
    if (tagof(c) == V_STRING && tagof(k) == V_STRING) {
        int64_t n = string_size(c), m = string_size(k);
        if (m == 0) return p_bool(1);
        if (m > n) return p_bool(0);
        const char *hay = string_data(c), *needle = string_data(k);
        for (int64_t i = 0; i + m <= n; i++)
            if (!memcmp(hay + i, needle, (size_t)m)) return p_bool(1);
        return p_bool(0);
    }
    if (tagof(c) == V_MODULE && tagof(k) == V_STRING)
        return p_bool(module_find_borrowed(c, string_data(k)) != NULL);
    return p_bool(0);
}

/* ============================ iteration ============================ */
static long long count_raw(PValue *v) {
    if (!v) return 0;
    if (tagof(v) == V_REF) v = cell_get_borrowed(v->as.reference.cell);
    if (tagof(v) == V_LIST) { P_LOCK(valueMutex); long long n = (long long)v->as.list.len; P_UNLOCK(valueMutex); return n; }
    if (tagof(v) == V_MAP) {
        if (v->as.map.viewEnv) return env_visible_count(v->as.map.viewEnv);
        P_LOCK(valueMutex); long long n = (long long)v->as.map.len; P_UNLOCK(valueMutex); return n;
    }
    if (tagof(v) == V_STRING) return string_size(v);
    if (tagof(v) == V_MODULE) {
        long long n = 0;
        P_LOCK(envMutex);
        for (EnvEntry *e = (EnvEntry *)v->as.module.exports->first; e; e = e->next) n++;
        P_UNLOCK(envMutex);
        return n;
    }
    return 0;
}
long long p_count(PValue *v) {
    if (!v) return 0;
    PValue *c = p_deref(v);
    PValue *h = meta_hook_of(c, P_META_LENGTH);
    if (h) {
        PValue *args[1] = {c};
        PValue *r = meta_invoke(h, args, 1);
        long long n = r ? integer(r) : 0;
        if (r) ref_or_release(r);
        return n;
    }
    return count_raw(v);
}
/* Iteration counts stay structural: p_iter_resolve substitutes an
   onIterate map's effective iterable before counting, and onLength is a
   len()/.count concern only. */
long long p_iter_count(PValue *v) { return count_raw(v); }
/* Owned, unregistered key/value for position `i` (0-based). */
static PValue *iter_key_fresh(PValue *v, long long i) {
    if (!v) return p_nil();
    if (tagof(v) == V_REF) v = cell_get_borrowed(v->as.reference.cell);
    if (tagof(v) == V_LIST) {
        long long n = p_count(v);
        if (i < 0 || i >= n) return p_nil();
        return raw_int(i + 1);
    }
    if (tagof(v) == V_MAP) {
        if (v->as.map.viewEnv) {
            EnvEntry *e = env_visible_entry(v->as.map.viewEnv, i);
            if (!e) return p_nil();
            return raw_string(e->key);
        }
        P_LOCK(valueMutex);
        Entry *e = v->as.map.first;
        for (long long n = 0; e && n < i; n++) e = e->next;
        PValue *key = e ? e->keyValue : p_nil();
        if (key) ref_or_borrow(key);
        P_UNLOCK(valueMutex);
        return key ? key : p_nil();
    }
    if (tagof(v) == V_MODULE) {
        long long n = 0;
        char *nameCopy = NULL;
        P_LOCK(envMutex);
        EnvEntry *e = (EnvEntry *)v->as.module.exports->first;
        while (e && n < i) { e = e->next; n++; }
        if (e) nameCopy = copy_cstr(e->key);
        P_UNLOCK(envMutex);
        if (!nameCopy) return p_nil();
        PValue *key = raw_string(nameCopy);
        free(nameCopy);
        return key;
    }
    return p_nil();
}
static PValue *iter_value_fresh(PValue *v, long long i) {
    if (!v) return p_nil();
    if (tagof(v) == V_REF) v = cell_get_borrowed(v->as.reference.cell);
    if (tagof(v) == V_LIST) return list_get_fresh(v, i + 1);
    if (tagof(v) == V_MAP) {
        if (v->as.map.viewEnv) {
            EnvEntry *e = env_visible_entry(v->as.map.viewEnv, i);
            if (!e) return p_nil();
            PValue *val = env_get_borrowed(v->as.map.viewEnv, e->key);
            return ref_or_borrow(val ? val : p_nil());
        }
        P_LOCK(valueMutex);
        Entry *e = v->as.map.first;
        for (long long n = 0; e && n < i; n++) e = e->next;
        PValue *val = e ? e->value : p_nil();
        if (val) ref_or_borrow(val);
        P_UNLOCK(valueMutex);
        return val ? val : p_nil();
    }
    if (tagof(v) == V_MODULE) {
        long long n = 0;
        PValue *val = NULL;
        P_LOCK(envMutex);
        EnvEntry *e = (EnvEntry *)v->as.module.exports->first;
        while (e && n < i) { e = e->next; n++; }
        if (e) val = ref_or_borrow(cell_get_borrowed(e->cell));
        P_UNLOCK(envMutex);
        return val ? val : p_nil();
    }
    return p_nil();
}
PValue *p_iter_key(PValue *v, long long i) { return own(iter_key_fresh(v, i)); }
PValue *p_iter_value(PValue *v, long long i) { return own(iter_value_fresh(v, i)); }
PValue *p_iter_unpack(PValue *v, long long i, long long target) {
    if (!v) return p_nil();
    if (tagof(v) == V_REF) v = cell_get_borrowed(v->as.reference.cell);
    if (tagof(v) == V_MAP || tagof(v) == V_MODULE) return target == 0 ? p_iter_key(v, i) : target == 1 ? p_iter_value(v, i) : p_nil();
    if (tagof(v) == V_LIST) {
        PValue *item = iter_value_fresh(v, i);
        PValue *key = raw_int(target + 1);
        PValue *out = index_fresh(item, key);
        ref_or_release(key);
        ref_or_release(item);
        return own(out);
    }
    return p_nil();
}

/* ============================ printing ============================ */
PValue *p_print_values(int64_t argc, PValue **argv) {
    P_LOCK(printMutex);
    for (int64_t i = 0; i < argc; i++) {
        if (i) fputc('\t', stdout);
        PValue *v = p_deref(argv[i]);
        if (!v || tagof(v) == V_NIL) fputs("nil", stdout);
        else if (tagof(v) == V_STRING) fwrite(v->as.string.data, 1, (size_t)v->as.string.len, stdout);
        else if (p_is_int(v)) printf("%lld", integer(v));
        else if (tagof(v) == V_FLOAT) printf("%.15g", v->as.real);
        else if (tagof(v) == V_BOOL) fputs(v->as.boolean ? "true" : "false", stdout);
        else if (tagof(v) == V_LIST) fputs("<list>", stdout);
        else if (tagof(v) == V_MAP) {
            PValue *s = meta_string_or_null(v);
            if (s) {
                fwrite(string_data(s), 1, (size_t)string_size(s), stdout);
                ref_or_release(s);
            } else fputs("<map>", stdout);
        }
        else if (tagof(v) == V_TASK) fputs("<task>", stdout);
        else if (tagof(v) == V_MODULE) {
            const char *disp = module_display_name(v);
            if (disp && *disp) printf("<module %s>", disp);
            else fputs("<module>", stdout);
        }
        else fputs("<function>", stdout);
    }
    fputc('\n', stdout);
    fflush(stdout);
    P_UNLOCK(printMutex);
    return p_nil();
}
PValue *p_nil_value(void) { return p_nil(); }

/* ============================ deep copy (.copy()) ============================ */
struct CopyMemo { PValue **from; PValue **to; size_t len, cap; };
static PValue *copy_entry(PValue *value) {
    CopyMemo memo = {0};
    PValue *out = copy_impl(value, &memo);
    free(memo.from);
    free(memo.to);
    return out;
}
static PValue *copy_impl(PValue *value, CopyMemo *memo) {
    if (!value) return ref_or_borrow(p_nil());
    if (tagof(value) == V_FUNCTION || tagof(value) == V_TASK || tagof(value) == V_REF) return ref_or_borrow(value);
    if (p_is_int(value) || tagof(value) == V_FLOAT || tagof(value) == V_BOOL || tagof(value) == V_NIL) {
        /* scalars are immutable; share the boxed value with an owned retain */
        return ref_or_borrow(value);
    }
    if (tagof(value) == V_STRING) return raw_string_len(value->as.string.data, value->as.string.len);
    for (size_t i = 0; i < memo->len; i++) if (memo->from[i] == value) return ref_or_borrow(memo->to[i]);
    PValue *copy = NULL;
    if (tagof(value) == V_LIST) copy = raw_list();
    else if (tagof(value) == V_MAP) copy = raw_map();
    else return ref_or_borrow(value);
    if (memo->len == memo->cap) {
        size_t cap = memo->cap ? memo->cap * 2 : 16;
        memo->from = (PValue **)xrealloc(memo->from, cap * sizeof(PValue *));
        memo->to = (PValue **)xrealloc(memo->to, cap * sizeof(PValue *));
        memo->cap = cap;
    }
    memo->from[memo->len] = value;
    memo->to[memo->len++] = copy;
    if (tagof(value) == V_LIST) {
        size_t n = value->as.list.len;
        if (value->as.list.storageKind==P_LIST_INT) {
            for (size_t i = 0; i < n; i++) list_add_long(copy,list_load_int(value,i));
        } else if(value->as.list.storageKind) {
            for(size_t i=0;i<n;i++){PValue*item=list_packed_value(value,i);list_add_impl(copy,item);if(item&&item->rc>=0)ref_or_release(item);}
        } else {
            for (size_t i = 0; i < n; i++) {
                PValue *el = copy_impl(value->as.list.items[i], memo);
                list_add_impl(copy, el);
                ref_or_release(el);
            }
        }
    } else {
        if (value->as.map.viewEnv) {
            long long n = env_visible_count(value->as.map.viewEnv);
            for (long long i = 0; i < n; i++) {
                EnvEntry *e = env_visible_entry(value->as.map.viewEnv, i);
                if (!e) continue;
                PValue *key = raw_string(e->key);
                PValue *val = ref_or_borrow(env_get_borrowed(value->as.map.viewEnv, e->key));
                map_set_value(copy, key, val);
                ref_or_release(key);
                ref_or_release(val);
            }
        } else {
            for (Entry *e = value->as.map.first; e; e = e->next) {
                PValue *key = copy_impl(e->keyValue, memo);
                PValue *val = copy_impl(e->value, memo);
                map_set_value(copy, key, val);
                ref_or_release(key);
                ref_or_release(val);
            }
        }
    }
    if (tagof(value) == V_MAP && value->meta) copy->meta = meta_clone(value->meta);
    return copy;
}
PValue *p_copy_value(PValue *value) { return own(copy_entry(value)); }

/* ============================ calls, arguments, tasks ============================ */
/* Registered malloc'd argument array with every slot filled (missing args are
   nil). Borrowed argument values are not retained. */
PValue **p_args_copy(PValue **argv, int64_t argc, int64_t count) {
    int64_t n = count > argc ? count : argc;
    if (n < 0) n = 0;
    PValue **out = (PValue **)xmalloc((size_t)(n ? n : 1) * sizeof(PValue *));
    res_push(thread_state(), RES_FREE, out);
    for (int64_t i = 0; i < n; i++) {
        PValue *v = (argv && i < argc) ? argv[i] : NULL;
        out[i] = v ? v : p_nil();
    }
    return out;
}
PValue *p_arg_raw(PValue **argv, int64_t index, int64_t argc) {
    if (!argv || index < 0 || index >= argc) return p_nil();
    PValue *v = argv[index];
    return v ? v : p_nil();
}
/* Retains `result`, pops the callee scope resources (no GC while the result
   is unregistered), registers the result and returns it. Every generated
   function returns through this helper. */
PValue *p_exit(PValue *result, int64_t mark) {
    PValue *keep = ref_or_borrow(result ? result : p_nil());
    pop_to(mark, 0);
    if (keep && !p_value_is_tagged_int(keep) && keep->rc >= 0) res_push(thread_state(), RES_VALUE, keep);
    return keep;
}
static PValue *p_spawn_async(PValue *fnValue, int64_t argc, PValue **argv);
PValue *p_call(PValue *fnValue, int64_t argc, PValue **argv) {
    PValue *fn = p_deref(fnValue);
    if (argc < 0) { raise_error(P_ERR_TYPE, "invalid argument count"); return p_nil(); }
    {
        PValue *callHook = meta_hook_of(fn, P_META_CALL);
        if (callHook) {
            PValue **args2 = (PValue **)xmalloc(sizeof(PValue *) * (size_t)(argc + 1));
            args2[0] = fn;
            for (int64_t i = 0; i < argc; i++) args2[i + 1] = argv[i];
            PValue *r = meta_invoke(callHook, args2, argc + 1);
            free(args2);
            return own(r);
        }
    }
    if (!fn || tagof(fn) != V_FUNCTION || !fn->as.function.call) {
        raise_error(P_ERR_TYPE, "attempt to call a non-function");
        return p_nil();
    }
    if (fn->as.function.kind == 1) return p_spawn_async(fnValue, argc, argv);
    if (fn->as.function.kind == 2) return p_spawn(fnValue, argc, argv, 1);
    PValue *result = fn->as.function.call(fn->as.function.env, argc, argv);
    return result ? result : p_nil();
}
/* Prints an uncaught runtime error in a readable `type: message` form. */
static void report_error(PValue *error) {
    PValue *msg = (error && tagof(error) == V_MAP) ? field_fresh(error, "message") : NULL;
    PValue *ty = (error && tagof(error) == V_MAP) ? field_fresh(error, "type") : NULL;
    const char *m = msg ? string_data(msg) : string_data(error);
    const char *t = ty && tagof(ty) == V_STRING ? string_data(ty) : "Error";
    fprintf(stderr, "piskra: %s: %s\n", t, m);
    fflush(stderr);
    if (msg) ref_or_release(msg);
    if (ty) ref_or_release(ty);
}
PValue *p_call_top(PValue *fn, int64_t argc, PValue **argv) {
    PValue *result = p_nil();
    PValue *error = NULL;
    if (!call_guarded(fn, argc, argv, &result, &error)) return result;
    report_error(error);
    if (error) ref_or_release(error);
    fflush(NULL);
    exit(1);
}

static void wake_fibers(Fiber *list);
static void event_loop_stop(void);
static PValue *fiber_await(PValue *value);
static PValue *await_finish(PTask *task);
static void run_task_body(PTask *task) {
    PValue *result = NULL;
    PValue *error = NULL;
    int failed = call_guarded(task->function, task->argc, task->args, &result, &error);
    pthread_mutex_lock(&task->mutex);
    if (failed) {
        task->failed = 1;
        task->error = error; /* owned by task, unregistered */
    } else {
        task->result = result ? ref_or_borrow(result) : p_nil();
    }
    task->finished = 1;
    Fiber *waiters = task->waiters;
    task->waiters = NULL;
    pthread_cond_broadcast(&task->completed);
    pthread_mutex_unlock(&task->mutex);
    wake_fibers(waiters);
}

static void *task_worker(void *opaque) {
    PTask *task = (PTask *)opaque;
    ThreadState state;
    thread_state_register_worker(&state);
    run_task_body(task);
    state.gcDisabled++;
    pop_to(0, 0); /* release worker-local temporaries; task holds its own refs */
    state.gcDisabled--;
    thread_state_unregister(&state);
    __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
    return NULL;
}


/* ============================ thread-task pool ============================
   Thread tasks (`thread function`, `spawn`, `parallel`) normally run on a
   small pool of persistent worker threads instead of creating (and tearing
   down) an OS thread per task — creating a thread that runs a few
   microseconds of work otherwise costs more than the work itself. Workers
   are created lazily on the first thread spawn, sized to the hardware
   concurrency; before that the runtime stays on its lock-free
   single-threaded fast paths. Each worker owns one ThreadState and its TLS
   slab pools for its whole lifetime; between jobs the resource stack and
   flow state are reset exactly as a dedicated thread's exit did. If pool
   creation fails entirely, spawns fall back to dedicated threads. */

static pthread_mutex_t poolMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t poolCond = PTHREAD_COND_INITIALIZER;
static PTask *poolHead, *poolTail;
static pthread_t *poolThreads;
static int64_t poolCount;
static int poolStarted; /* creation attempted (success makes poolCount > 0) */
static int poolStop;    /* set at shutdown: workers exit once drained */

static int64_t cpu_count(void) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors ? (int64_t)si.dwNumberOfProcessors : 4;
#else
    int64_t n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? n : 4;
#endif
}

static _Thread_local int inPoolWorker; /* 1 on pool worker threads */

/* poolMutex must be held. */
static PTask *pool_dequeue_locked(void) {
    PTask *task = poolHead;
    if (task) {
        poolHead = task->qnext;
        task->qnext = NULL;
        if (!poolHead) poolTail = NULL;
    }
    return task;
}

static void *pool_worker_main(void *unused) {
    (void)unused;
    ThreadState state;
    thread_state_register_worker(&state);
    inPoolWorker = 1;
    for (;;) {
        PTask *task;
        P_LOCK(poolMutex);
        while (!poolHead && !poolStop) pthread_cond_wait(&poolCond, &poolMutex);
        task = pool_dequeue_locked();
        P_UNLOCK(poolMutex);
        if (!task) break; /* stopped and drained */
        run_task_body(task);
        state.gcDisabled++;
        pop_to(0, 0); /* release job temporaries; the task holds its own refs */
        state.gcDisabled--;
        if (state.flowValue) { ref_or_release(state.flowValue); state.flowValue = NULL; }
        state.flowKind = 0;
        state.excTop = NULL;
        __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
    }
    inPoolWorker = 0;
    thread_state_unregister(&state); /* drains the TLS slab pools */
    return NULL;
}

/* Run one queued job inline on the calling pool worker. Used by
   work-helping awaits (see join_task): a worker that must wait for a
   pooled task runs queued jobs instead of blocking, so nested
   spawn-and-await chains can never deadlock the pool. The caller's
   resource-stack depth and flow state are restored afterwards. Returns
   1 when a job ran. */
static int pool_help_one(void) {
    PTask *job;
    ThreadState *st;
    int64_t savedLen;
    int savedFlowKind;
    PValue *savedFlow;
    PExcFrame *savedExc;
    P_LOCK(poolMutex);
    job = pool_dequeue_locked();
    P_UNLOCK(poolMutex);
    if (!job) return 0;
    st = thread_state();
    savedLen = (int64_t)st->len;
    savedFlowKind = st->flowKind;
    savedFlow = st->flowValue;
    st->flowValue = NULL;
    st->flowKind = 0;
    savedExc = st->excTop;
    run_task_body(job);
    pop_to(savedLen, 0); /* release the helped job's temporaries */
    if (st->flowValue) { ref_or_release(st->flowValue); st->flowValue = NULL; }
    st->flowKind = savedFlowKind;
    st->flowValue = savedFlow;
    st->excTop = savedExc;
    __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
    return 1;
}

static int ensure_pool(void) {
    P_LOCK(poolMutex);
    if (poolStarted) {
        int ok = poolCount > 0;
        P_UNLOCK(poolMutex);
        return ok;
    }
    poolStarted = 1;
    {
        int64_t want = cpu_count();
        int64_t i;
        if (want < 1) want = 1;
        if (want > 64) want = 64;
        poolThreads = (pthread_t *)xmalloc((size_t)want * sizeof(pthread_t));
        poolCount = 0;
        for (i = 0; i < want; i++) {
            if (pthread_create(&poolThreads[poolCount], NULL, pool_worker_main, NULL) != 0) break;
            poolCount++;
        }
    }
    P_UNLOCK(poolMutex);
    return poolCount > 0;
}

/* Queue a thread task on the pool. Returns 1 when queued, 0 when no pool
   is available (caller falls back to a dedicated thread), and -1 when the
   pool is stopping (shutdown in progress; caller must not touch the task,
   which shutdown may already own). */
static int pool_submit(PTask *task) {
    if (!ensure_pool()) return 0;
    P_LOCK(poolMutex);
    if (poolStop) {
        P_UNLOCK(poolMutex);
        return -1;
    }
    task->isPooled = 1;
    task->qnext = NULL;
    if (poolTail) poolTail->qnext = task; else poolHead = task;
    poolTail = task;
    pthread_cond_signal(&poolCond);
    P_UNLOCK(poolMutex);
    return 1;
}

/* Begin stopping: workers finish queued jobs, then exit. Idempotent. */
static void pool_stop_begin(void) {
    P_LOCK(poolMutex);
    if (!poolStop) {
        poolStop = 1;
        pthread_cond_broadcast(&poolCond);
    }
    P_UNLOCK(poolMutex);
}

/* Stop (idempotent) and join the workers. Call only after all tasks have
   been joined, so the queue is drained and workers are parked or exiting. */
static void pool_stop(void) {
    int64_t i;
    pool_stop_begin();
    for (i = 0; i < poolCount; i++) pthread_join(poolThreads[i], NULL);
    free(poolThreads);
    poolThreads = NULL;
    poolCount = 0;
}

/* ============================ fibers (async tasks) ============================
   An `async function` call never runs the body inline and never takes an
   OS thread: it creates a fiber (own stack, own ThreadState) on a single
   event-loop thread and returns a task handle immediately. Inside a
   fiber, `await` on an unfinished task registers the fiber as a waiter
   and switches back to the loop, so other fibers keep running. Thread
   tasks (`thread function`, `spawn`, `parallel`) finish on their worker
   threads and wake any waiting fibers via wake_fibers(). */

#define FIBER_STACK_SIZE (8u << 20)
#define FIBER_STACK_CACHE_MAX 32

static _Thread_local Fiber *currentFiber;
static FiberCtx loopCtx;
static pthread_t loopThread;
static int loopStarted, loopStop;
static pthread_mutex_t loopMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t loopCond = PTHREAD_COND_INITIALIZER;
static Fiber *readyHead, *readyTail;
static Fiber *timerHead; /* fibers suspended in wait(), by deadline order of arrival */
static void *fiberStackCache[FIBER_STACK_CACHE_MAX];
static int fiberStackCacheN; /* loop thread only (freed after it joins) */
#if !defined(__x86_64__) && !defined(__aarch64__)
static ucontext_t loopUc;
static _Thread_local Fiber *fiberStartArg;
#endif

#if defined(_WIN32) && defined(__x86_64__)
__attribute__((naked)) static void fiber_ctx_switch(FiberCtx *from, FiberCtx *to) {
    /* Microsoft x64 ABI: from=rcx, to=rdx; preserve general and XMM callee-saved registers. */
    __asm__ volatile(
        "movq %rsp, 0(%rcx)\n\t"
        "movq %rbx, 8(%rcx)\n\t"
        "movq %rbp, 16(%rcx)\n\t"
        "movq %rdi, 24(%rcx)\n\t"
        "movq %rsi, 32(%rcx)\n\t"
        "movq %r12, 40(%rcx)\n\t"
        "movq %r13, 48(%rcx)\n\t"
        "movq %r14, 56(%rcx)\n\t"
        "movq %r15, 64(%rcx)\n\t"
        "movdqu %xmm6, 80(%rcx)\n\t"
        "movdqu %xmm7, 96(%rcx)\n\t"
        "movdqu %xmm8, 112(%rcx)\n\t"
        "movdqu %xmm9, 128(%rcx)\n\t"
        "movdqu %xmm10, 144(%rcx)\n\t"
        "movdqu %xmm11, 160(%rcx)\n\t"
        "movdqu %xmm12, 176(%rcx)\n\t"
        "movdqu %xmm13, 192(%rcx)\n\t"
        "movdqu %xmm14, 208(%rcx)\n\t"
        "movdqu %xmm15, 224(%rcx)\n\t"
        "movq 0(%rdx), %rsp\n\t"
        "movq 8(%rdx), %rbx\n\t"
        "movq 16(%rdx), %rbp\n\t"
        "movq 24(%rdx), %rdi\n\t"
        "movq 32(%rdx), %rsi\n\t"
        "movq 40(%rdx), %r12\n\t"
        "movq 48(%rdx), %r13\n\t"
        "movq 56(%rdx), %r14\n\t"
        "movq 64(%rdx), %r15\n\t"
        "movdqu 80(%rdx), %xmm6\n\t"
        "movdqu 96(%rdx), %xmm7\n\t"
        "movdqu 112(%rdx), %xmm8\n\t"
        "movdqu 128(%rdx), %xmm9\n\t"
        "movdqu 144(%rdx), %xmm10\n\t"
        "movdqu 160(%rdx), %xmm11\n\t"
        "movdqu 176(%rdx), %xmm12\n\t"
        "movdqu 192(%rdx), %xmm13\n\t"
        "movdqu 208(%rdx), %xmm14\n\t"
        "movdqu 224(%rdx), %xmm15\n\t"
        "movq 72(%rdx), %rcx\n\t"
        "ret\n\t");
}
#elif defined(__x86_64__)
__attribute__((naked)) static void fiber_ctx_switch(FiberCtx *from, FiberCtx *to) {
    __asm__ volatile(
        "movq %rsp, 0(%rdi)\n\t"
        "movq %rbx, 8(%rdi)\n\t"
        "movq %rbp, 16(%rdi)\n\t"
        "movq %r12, 24(%rdi)\n\t"
        "movq %r13, 32(%rdi)\n\t"
        "movq %r14, 40(%rdi)\n\t"
        "movq %r15, 48(%rdi)\n\t"
        "movq 0(%rsi), %rsp\n\t"
        "movq 8(%rsi), %rbx\n\t"
        "movq 16(%rsi), %rbp\n\t"
        "movq 24(%rsi), %r12\n\t"
        "movq 32(%rsi), %r13\n\t"
        "movq 40(%rsi), %r14\n\t"
        "movq 48(%rsi), %r15\n\t"
        "movq 56(%rsi), %rdi\n\t"
        "ret\n\t");
}
#elif defined(__aarch64__)
__attribute__((naked)) static void fiber_ctx_switch(FiberCtx *from, FiberCtx *to) {
    __asm__ volatile(
        "stp x19, x20, [x0]\n\t"
        "stp x21, x22, [x0, 16]\n\t"
        "stp x23, x24, [x0, 32]\n\t"
        "stp x25, x26, [x0, 48]\n\t"
        "stp x27, x28, [x0, 64]\n\t"
        "stp x29, x30, [x0, 80]\n\t"
        "str sp, [x0, 96]\n\t"
        "ldp x19, x20, [x1]\n\t"
        "ldp x21, x22, [x1, 16]\n\t"
        "ldp x23, x24, [x1, 32]\n\t"
        "ldp x25, x26, [x1, 48]\n\t"
        "ldp x27, x28, [x1, 64]\n\t"
        "ldp x29, x30, [x1, 80]\n\t"
        "ldr x9, [x1, 96]\n\t"
        "mov sp, x9\n\t"
        "ldr x0, [x1, 104]\n\t"
        "ret\n\t");
}
#endif

static void fiber_trampoline(Fiber *f);
#if !defined(__x86_64__) && !defined(__aarch64__)
static void fiber_trampoline_entry(void) { fiber_trampoline(fiberStartArg); }
#endif

static void fiber_ctx_make(FiberCtx *ctx, void *base, size_t size, Fiber *arg) {
#if defined(__x86_64__)
    uintptr_t top = ((uintptr_t)base + size) & ~(uintptr_t)15;
    memset(ctx, 0, sizeof *ctx);
    void **slot = (void **)(top - 16);
    *slot = (void *)fiber_trampoline;
    ctx->sp = slot;
    ctx->arg = arg;
#elif defined(__aarch64__)
    uintptr_t top = ((uintptr_t)base + size) & ~(uintptr_t)15;
    memset(ctx, 0, sizeof *ctx);
    ctx->lr = (void *)fiber_trampoline;
    ctx->sp = (void *)top;
    ctx->arg = arg;
#else
    (void)arg;
    memset(ctx, 0, sizeof *ctx);
    getcontext(&ctx->uc);
    ctx->uc.uc_stack.ss_sp = base;
    ctx->uc.uc_stack.ss_size = size;
    ctx->uc.uc_link = &loopUc;
    makecontext(&ctx->uc, fiber_trampoline_entry, 0);
#endif
}

static void fiber_ctx_swap(FiberCtx *from, FiberCtx *to) {
/* Returns when the counterpart context switches back to this one. */
#if defined(__x86_64__) || defined(__aarch64__)
    fiber_ctx_switch(from, to);
#else
    swapcontext(&from->uc, &to->uc);
#endif
}

static void *fiber_stack_get(void) {
    if (fiberStackCacheN > 0) return fiberStackCache[--fiberStackCacheN];
    void *p = malloc(FIBER_STACK_SIZE);
    if (!p) { fprintf(stderr, "piskra: Memory: out of memory\n"); fflush(stderr); _exit(1); }
    return p;
}
static void fiber_stack_put(void *p) {
    if (fiberStackCacheN < FIBER_STACK_CACHE_MAX) fiberStackCache[fiberStackCacheN++] = p;
    else free(p);
}

static void enqueue_fiber(Fiber *f) {
    pthread_mutex_lock(&loopMutex);
    f->next = NULL;
    if (readyTail) readyTail->next = f; else readyHead = f;
    readyTail = f;
    pthread_cond_signal(&loopCond);
    pthread_mutex_unlock(&loopMutex);
}

static void wake_fibers(Fiber *list) {
    if (!list) return;
    Fiber *tail = list;
    while (tail->waitNext) tail = tail->waitNext;
    pthread_mutex_lock(&loopMutex);
    for (Fiber *f = list; f;) {
        Fiber *next = f->waitNext;
        f->next = next;
        f->waitNext = NULL;
        f = next;
    }
    if (readyTail) readyTail->next = list; else readyHead = list;
    readyTail = tail;
    pthread_cond_signal(&loopCond);
    pthread_mutex_unlock(&loopMutex);
}

static int ts_before(const struct timespec *a, const struct timespec *b) {
    return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}
/* Move every timer whose deadline has passed onto the ready tail.
   loopMutex must be held. */
static void timers_promote_locked(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    Fiber *expiredHead = NULL, *expiredTail = NULL;
    Fiber **link = &timerHead;
    while (*link) {
        Fiber *f = *link;
        if (!ts_before(&now, &f->deadline)) { /* deadline <= now: expired */
            *link = f->timerNext;
            f->timerNext = NULL;
            f->next = NULL;
            if (expiredTail) expiredTail->next = f; else expiredHead = f;
            expiredTail = f;
        } else link = &f->timerNext;
    }
    if (expiredHead) {
        if (readyTail) readyTail->next = expiredHead; else readyHead = expiredHead;
        readyTail = expiredTail;
    }
}
static int timers_earliest_locked(struct timespec *out) {
    Fiber *best = NULL;
    for (Fiber *f = timerHead; f; f = f->timerNext)
        if (!best || ts_before(&f->deadline, &best->deadline)) best = f;
    if (!best) return 0;
    *out = best->deadline;
    return 1;
}
/* Suspend the current fiber until sec seconds pass. The event loop keeps
   running other fibers meanwhile, waking this one when its deadline
   passes (see event_loop_main). */
static void p_fiber_sleep(double sec) {
    Fiber *self = currentFiber;
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += (time_t)sec;
    dl.tv_nsec += (int64_t)((sec - (double)(time_t)sec) * 1000000000.0);
    if (dl.tv_nsec >= 1000000000L) { dl.tv_nsec -= 1000000000L; dl.tv_sec++; }
    pthread_mutex_lock(&loopMutex);
    self->deadline = dl;
    self->timerNext = timerHead;
    timerHead = self;
    pthread_mutex_unlock(&loopMutex);
    fiber_ctx_swap(&self->ctx, &loopCtx);
}
/* Suspend the current fiber and requeue it at the ready tail, letting
   every other ready fiber run first (wait(0) as a cooperative yield). */
static void p_fiber_yield(void) {
    Fiber *self = currentFiber;
    enqueue_fiber(self);
    fiber_ctx_swap(&self->ctx, &loopCtx);
}
/* Link/unlink a fiber's ThreadState without touching t_state (which the
   spawner owns right now) and without draining pools (not thread exit). */
static void fiber_state_link(ThreadState *st) {
    memset(st, 0, sizeof *st);
    pthread_mutex_lock(&threadMutex);
    st->next = threadStates;
    threadStates = st;
    pthread_mutex_unlock(&threadMutex);
}
static void fiber_state_unlink(ThreadState *st) {
    pthread_mutex_lock(&threadMutex);
    ThreadState **link = &threadStates;
    while (*link && *link != st) link = &(*link)->next;
    if (*link) *link = st->next;
    pthread_mutex_unlock(&threadMutex);
    free(st->entries);
    st->entries = NULL; st->len = st->cap = 0;
}

static void fiber_destroy(Fiber *f) {
    fiber_state_unlink(&f->state);
    if (f->stack) fiber_stack_put(f->stack);
    free(f);
}

static void fiber_trampoline(Fiber *f) {
    PTask *task = f->task;
    PValue *result = NULL;
    PValue *error = NULL;
    int failed = call_guarded(task->function, task->argc, task->args, &result, &error);
    pthread_mutex_lock(&task->mutex);
    if (failed) {
        task->failed = 1;
        task->error = error; /* owned by task, unregistered */
    } else {
        task->result = result ? ref_or_borrow(result) : p_nil();
    }
    task->finished = 1;
    Fiber *waiters = task->waiters;
    task->waiters = NULL;
    pthread_cond_broadcast(&task->completed);
    pthread_mutex_unlock(&task->mutex);
    f->state.gcDisabled++;
    pop_to(0, 0); /* release fiber-local temporaries; the task holds its own refs */
    f->state.gcDisabled--;
    wake_fibers(waiters);
    f->done = 1;
    __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
    fiber_ctx_swap(&f->ctx, &loopCtx); /* never returns */
    abort();
}

static ThreadState loopThreadState;
static void *event_loop_main(void *unused) {
    (void)unused;
    thread_state_register_worker(&loopThreadState);
    for (;;) {
        pthread_mutex_lock(&loopMutex);
        for (;;) {
            timers_promote_locked();
            if (readyHead || loopStop) break;
            struct timespec dl;
            if (timers_earliest_locked(&dl))
                pthread_cond_timedwait(&loopCond, &loopMutex, &dl);
            else
                pthread_cond_wait(&loopCond, &loopMutex);
        }
        Fiber *f = readyHead;
        if (!f) { pthread_mutex_unlock(&loopMutex); break; }
        readyHead = f->next;
        if (!readyHead) readyTail = NULL;
        f->next = NULL;
        pthread_mutex_unlock(&loopMutex);
        if (!f->stack) {
            f->stack = fiber_stack_get();
            fiber_ctx_make(&f->ctx, f->stack, FIBER_STACK_SIZE, f);
#if !defined(__x86_64__) && !defined(__aarch64__)
            fiberStartArg = f;
#endif
        }
        t_state = &f->state;
        currentFiber = f;
        fiber_ctx_swap(&loopCtx, &f->ctx);
        currentFiber = NULL;
        t_state = &loopThreadState;
        if (f->done) fiber_destroy(f);
    }
    thread_state_unregister(&loopThreadState);
    return NULL;
}

static int ensure_event_loop(void) {
    pthread_mutex_lock(&loopMutex);
    if (!loopStarted) {
        loopStop = 0;
        if (pthread_create(&loopThread, NULL, event_loop_main, NULL) != 0) {
            pthread_mutex_unlock(&loopMutex);
            return 0;
        }
        loopStarted = 1;
    }
    pthread_mutex_unlock(&loopMutex);
    return 1;
}

static void event_loop_stop(void) {
    pthread_mutex_lock(&loopMutex);
    if (!loopStarted) { pthread_mutex_unlock(&loopMutex); return; }
    loopStop = 1;
    pthread_cond_broadcast(&loopCond);
    pthread_mutex_unlock(&loopMutex);
    pthread_join(loopThread, NULL);
    loopStarted = 0;
    loopStop = 0;
    for (int i = 0; i < fiberStackCacheN; i++) free(fiberStackCache[i]);
    fiberStackCacheN = 0;
}

/* `await` inside a fiber: suspend until the target task completes and the
   loop re-dispatches this fiber. No locks are held across the suspension,
   and the fiber's ThreadState/stack keep its temporaries intact. */
static PValue *fiber_await(PValue *value) {
    PValue *taskValue = p_deref(value);
    if (!taskValue || tagof(taskValue) != V_TASK || !taskValue->as.task) {
        raise_error(P_ERR_TYPE, "await expects a task");
        return p_nil();
    }
    PTask *task = taskValue->as.task;
    Fiber *self = currentFiber;
    pthread_mutex_lock(&task->mutex);
    if (!task->finished) {
        self->waitNext = task->waiters;
        task->waiters = self;
        pthread_mutex_unlock(&task->mutex);
        fiber_ctx_swap(&self->ctx, &loopCtx);
    } else {
        pthread_mutex_unlock(&task->mutex);
    }
    return await_finish(task);
}

static PValue *p_spawn_async(PValue *fnValue, int64_t argc, PValue **argv) {
    p_locks_active = 1;
    PValue *fn = p_deref(fnValue);
    if (!fn || tagof(fn) != V_FUNCTION || !fn->as.function.call) {
        raise_error(P_ERR_TYPE, "spawn expects a function call");
        return p_nil();
    }
    if (argc < 0) { raise_error(P_ERR_TYPE, "invalid async argument count"); return p_nil(); }
    PValue **args = argc ? (PValue **)xmalloc((size_t)argc * sizeof(PValue *)) : NULL;
    for (int64_t i = 0; i < argc; i++) {
        PValue *arg = argv ? p_deref(argv[i]) : p_nil();
        args[i] = ref_or_borrow(arg);
    }
    PTask *task = (PTask *)xcalloc(1, sizeof(PTask));
    pthread_mutex_init(&task->mutex, NULL);
    pthread_cond_init(&task->completed, NULL);
    task->function = ref_or_borrow(fn);
    task->args = args;
    task->argc = argc;
    task->isAsync = 1;
    Fiber *f = (Fiber *)xcalloc(1, sizeof(Fiber));
    f->task = task;
    task->fiber = f;
    fiber_state_link(&f->state);
    PValue *handle = new_value(V_TASK);
    handle->as.task = task;
    int refused = 0; /* 1 = shutting down, 2 = no event loop */
    if (!ensure_event_loop()) refused = 2;
    if (!refused) {
        P_LOCK(taskMutex);
        if (shuttingDown) refused = 1;
        else { task->next = tasks; tasks = task; }
        P_UNLOCK(taskMutex);
    }
    if (refused) {
        fiber_state_unlink(&f->state);
        free(f);
        ref_or_release(task->function);
        for (int64_t i = 0; i < argc; i++) ref_or_release(task->args[i]);
        free(task->args);
        pthread_cond_destroy(&task->completed);
        pthread_mutex_destroy(&task->mutex);
        free(task);
        ref_or_release(handle);
        raise_error(P_ERR_TYPE, refused == 2 ? "failed to create event loop" : "cannot spawn while shutting down");
        return p_nil();
    }
    own(handle);
    __atomic_add_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
    enqueue_fiber(f);
    return handle;
}

PValue *p_spawn(PValue *fnValue, int64_t argc, PValue **argv, int64_t parallel) {
    p_locks_active = 1;
    PValue *fn = p_deref(fnValue);
    if (!fn || tagof(fn) != V_FUNCTION || !fn->as.function.call) {
        raise_error(P_ERR_TYPE, "spawn expects a function call");
        return p_nil();
    }
    if (argc < 0) { raise_error(P_ERR_TYPE, "invalid async argument count"); return p_nil(); }
    if (fn->as.function.kind == 1) return p_spawn_async(fnValue, argc, argv);
    PValue **args = argc ? (PValue **)xmalloc((size_t)argc * sizeof(PValue *)) : NULL;
    for (int64_t i = 0; i < argc; i++) {
        PValue *arg = argv ? p_deref(argv[i]) : p_nil();
        args[i] = ref_or_borrow(arg);
    }
    PTask *task = (PTask *)xcalloc(1, sizeof(PTask));
    pthread_mutex_init(&task->mutex, NULL);
    pthread_cond_init(&task->completed, NULL);
    task->function = ref_or_borrow(fn);
    task->args = args;
    task->argc = argc;
    task->parallel = !!parallel;
    PValue *handle = new_value(V_TASK);
    handle->as.task = task;
    P_LOCK(taskMutex);
    task->next = tasks;
    tasks = task;
    P_UNLOCK(taskMutex);
    own(handle);
    __atomic_add_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
    {
        int queued = pool_submit(task);
        if (queued < 0) {
            /* Shutdown owns the task now; do not touch its fields. */
            __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
            raise_error(P_ERR_TYPE, "cannot spawn while shutting down");
            return p_nil();
        }
        if (!queued) {
            int status;
            P_LOCK(taskMutex);
            if (shuttingDown) {
                P_UNLOCK(taskMutex);
                __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
                raise_error(P_ERR_TYPE, "cannot spawn while shutting down");
                return p_nil();
            }
            status = pthread_create(&task->thread, NULL, task_worker, task);
            P_UNLOCK(taskMutex);
            if (status != 0) {
                __atomic_sub_fetch(&activeTasks, 1, __ATOMIC_ACQ_REL);
                ref_or_release(task->function);
                for (int64_t i = 0; i < argc; i++) ref_or_release(task->args[i]);
                free(task->args);
                pthread_cond_destroy(&task->completed);
                pthread_mutex_destroy(&task->mutex);
                free(task);
                raise_error(P_ERR_TYPE, "failed to create native task");
                return p_nil();
            }
        }
    }
    return handle;
}
static void join_task(PTask *task) {
    pthread_mutex_lock(&task->mutex);
    if (task->joined) { pthread_mutex_unlock(&task->mutex); return; }
    if (task->isAsync || task->isPooled) {
        /* No dedicated OS thread to join: a fiber finishes on the
           event-loop thread and a pooled task on a pool worker; both
           broadcast completion like a dedicated worker would. */
        if (task->isPooled && inPoolWorker) {
            /* Work-helping await: instead of blocking this worker while
               the awaited task sits in the queue behind it, run queued
               jobs inline until the task finishes. The task mutex is
               dropped while helping (a helped job may await this task),
               and polling waits are short. */
            for (;;) {
                if (task->finished) break;
                pthread_mutex_unlock(&task->mutex);
                if (!pool_help_one()) {
#if defined(_WIN32)
                    Sleep(1);
                    pthread_mutex_lock(&task->mutex);
#else
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 1000000L;
                    if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
                    pthread_mutex_lock(&task->mutex);
                    if (!task->finished) pthread_cond_timedwait(&task->completed, &task->mutex, &ts);
#endif
                } else {
                    pthread_mutex_lock(&task->mutex);
                }
            }
        } else {
            while (!task->finished) pthread_cond_wait(&task->completed, &task->mutex);
        }
        task->joined = 1;
        pthread_mutex_unlock(&task->mutex);
        return;
    }
    while (task->joining) pthread_cond_wait(&task->completed, &task->mutex);
    if (task->finished) { task->joined = 1; pthread_mutex_unlock(&task->mutex); return; }
    task->joining = 1;
    pthread_mutex_unlock(&task->mutex);
    pthread_join(task->thread, NULL);
    pthread_mutex_lock(&task->mutex);
    task->joined = 1; task->joining = 0;
    pthread_cond_broadcast(&task->completed);
    pthread_mutex_unlock(&task->mutex);
}
static PValue *await_finish(PTask *task) {
    pthread_mutex_lock(&task->mutex);
    int failed = task->failed;
    PValue *result = task->result;
    PValue *error = task->error;
    PValue *held = NULL;
    if (failed) held = error ? ref_or_borrow(error) : NULL;
    pthread_mutex_unlock(&task->mutex);
    if (failed) {
        PValue *err;
        if (held && tagof(held) == V_MAP) {
            PValue *msg = field_fresh(held, "message");
            PValue *ty = field_fresh(held, "type");
            err = make_error_map_owned(msg, ty);
            ref_or_release(msg);
            ref_or_release(ty);
        } else {
            PValue *m = held ? to_string_fresh(held) : raw_string("task failed");
            err = make_error_map_owned(m, raw_string("Error"));
            ref_or_release(m);
        }
        if (held) ref_or_release(held);
        raise_value_owned(err);
        return p_nil();
    }
    return own(ref_or_borrow(result ? result : p_nil()));
}

PValue *p_await(PValue *value) {
    if (currentFiber) return fiber_await(value);
    PValue *taskValue = p_deref(value);
    if (!taskValue || tagof(taskValue) != V_TASK || !taskValue->as.task) {
        raise_error(P_ERR_TYPE, "await expects a task");
        return p_nil();
    }
    PTask *task = taskValue->as.task;
    join_task(task);
    return await_finish(task);
}

/* ============================ garbage collection ============================ */
typedef struct MarkStack { PValue **values; size_t vlen, vcap; PEnv **envs; size_t elen, ecap; PCell **cells; size_t clen, ccap; } MarkStack;
static void ms_value(MarkStack *ms, PValue *v) {
    if (!v) return;
    if (p_value_is_tagged_int(v)) return;
    if (v->rc < 0) return;
    if (!value_is_gc(v)) return;
    if (v->gcMark) return;
    v->gcMark = 1;
    if (ms->vlen == ms->vcap) { ms->vcap = ms->vcap ? ms->vcap * 2 : 256; ms->values = (PValue **)xrealloc(ms->values, ms->vcap * sizeof(PValue *)); }
    ms->values[ms->vlen++] = v;
}
static void ms_env(MarkStack *ms, PEnv *e) {
    if (!e || e->gcMark) return;
    e->gcMark = 1;
    if (ms->elen == ms->ecap) { ms->ecap = ms->ecap ? ms->ecap * 2 : 128; ms->envs = (PEnv **)xrealloc(ms->envs, ms->ecap * sizeof(PEnv *)); }
    ms->envs[ms->elen++] = e;
}
static void ms_cell(MarkStack *ms, PCell *c) {
    if (!c || c->gcMark) return;
    c->gcMark = 1;
    if (ms->clen == ms->ccap) { ms->ccap = ms->ccap ? ms->ccap * 2 : 256; ms->cells = (PCell **)xrealloc(ms->cells, ms->ccap * sizeof(PCell *)); }
    ms->cells[ms->clen++] = c;
}
static void gc_mark_all(MarkStack *ms) {
    P_LOCK(threadMutex);
    for (ThreadState *st = threadStates; st; st = st->next) {
        for (size_t i = 0; i < st->len; i++) {
            ResEntry e = st->entries[i];
            if (e.kind == RES_VALUE) ms_value(ms, (PValue *)e.ptr);
            else if (e.kind == RES_ENV) ms_env(ms, (PEnv *)e.ptr);
            else if (e.kind == RES_CELL) ms_cell(ms, (PCell *)e.ptr);
        }
        if (st->flowValue) ms_value(ms, st->flowValue);
    }
    for (PExcFrame *f = excFrames; f; f = f->next) if (f->error) ms_value(ms, f->error);
    P_UNLOCK(threadMutex);
    ms_env(ms, globalEnv);
    for (ModuleEntry *me = moduleList; me; me = me->next) {
        if (me->value) ms_value(ms, me->value);
        if (me->initResult) ms_value(ms, me->initResult);
        if (me->moduleEnv) ms_env(ms, me->moduleEnv);
        if (me->exportsEnv) ms_env(ms, me->exportsEnv);
    }
    P_LOCK(extensionMutex);
    for (Extension *e = extensions; e; e = e->next) ms_value(ms, e->function);
    P_UNLOCK(extensionMutex);
    P_LOCK(taskMutex);
    for (PTask *t = tasks; t; t = t->next) {
        ms_value(ms, t->function);
        ms_value(ms, t->result);
        ms_value(ms, t->error);
        for (int64_t i = 0; i < t->argc; i++) ms_value(ms, t->args[i]);
    }
    P_UNLOCK(taskMutex);
    while (ms->vlen || ms->elen || ms->clen) {
        while (ms->vlen) {
            PValue *v = ms->values[--ms->vlen];
            switch (tagof(v)) {
                case V_LIST:
                    if (!v->as.list.storageKind)
                        for (size_t i = 0; i < v->as.list.len; i++) ms_value(ms, v->as.list.items[i]);
                    break;
                case V_MAP:
                    for (Entry *e = v->as.map.first; e; e = e->next) {
                        ms_value(ms, e->keyValue);
                        ms_value(ms, e->value);
                    }
                    if (v->as.map.viewEnv) ms_env(ms, v->as.map.viewEnv);
                    break;
                case V_FUNCTION: ms_env(ms, v->as.function.env); break;
                case V_MODULE: ms_env(ms, v->as.module.exports); break;
                case V_REF: ms_cell(ms, v->as.reference.cell); break;
                default: break;
            }
            if (v->meta)
                for (int i = 0; i < P_META_COUNT; i++) ms_value(ms, v->meta->hooks[i]);
        }
        while (ms->elen) {
            PEnv *e = ms->envs[--ms->elen];
            ms_env(ms, e->parent);
            for (EnvEntry *item = (EnvEntry *)e->first; item; item = item->next) ms_cell(ms, item->cell);
        }
        while (ms->clen) {
            PCell *c = ms->cells[--ms->clen];
            ms_value(ms, c->value);
        }
    }
}
/* Phase 1b of collection: every dead object has been unlinked and flagged
   gcGone. Cut edges between dead objects before any of them is freed, so the
   destruction cascade of one dead object never touches another (already
   freed) dead object. Incoming references from live objects cannot exist:
   marking would have reached anything a live object points at. */
static void gc_sever_value(PValue *v) {
    switch (tagof(v)) {
        case V_LIST:
            if (!v->as.list.storageKind && v->as.list.items) {
                for (size_t i = 0; i < v->as.list.len; i++) {
                    PValue *item = v->as.list.items[i];
                    if (item && !value_is_gone(item)) continue;
                    if (item && value_is_gone(item)) v->as.list.items[i] = NULL;
                }
            }
            break;
        case V_MAP: {
            for (Entry *e = v->as.map.first; e; e = e->next) {
                if (e->keyValue && value_is_gone(e->keyValue)) e->keyValue = NULL;
                if (e->value && value_is_gone(e->value)) e->value = NULL;
            }
            if (v->as.map.viewEnv && value_is_gone((PValue *)v->as.map.viewEnv)) v->as.map.viewEnv = NULL;
            break;
        }
        case V_FUNCTION:
            if (v->as.function.env && (v->as.function.env->gcGone || v->as.function.env->rc < 0)) v->as.function.env = NULL;
            break;
        case V_MODULE:
            if (v->as.module.exports && (v->as.module.exports->gcGone || v->as.module.exports->rc < 0)) v->as.module.exports = NULL;
            break;
        case V_REF:
            if (v->as.reference.cell && (v->as.reference.cell->gcGone || v->as.reference.cell->rc < 0)) v->as.reference.cell = NULL;
            break;
        default: break;
    }
    if (v->meta) {
        for (int i = 0; i < P_META_COUNT; i++) {
            PValue *h = v->meta->hooks[i];
            if (h && (h->gcGone || h->rc < 0)) v->meta->hooks[i] = NULL;
        }
    }
}
static void gc_sever_env(PEnv *env) {
    for (EnvEntry *e = (EnvEntry *)env->first; e; e = e->next) {
        if (e->cell && (e->cell->gcGone || e->cell->rc < 0)) e->cell = NULL;
    }
    if (env->parent && (env->parent->gcGone || env->parent->rc < 0)) env->parent = NULL;
}
static void gc_sever_cell(PCell *cell) {
    if (cell->value && value_is_gone(cell->value)) cell->value = NULL;
}

static void gc_collect(int all) {
    (void)all;
    profile_add(&profGcRuns, 1);
    if (gcCollecting) return;
    if (p_locks_active && __atomic_load_n(&activeTasks, __ATOMIC_ACQUIRE) != 0) return; /* defer while workers run */
    gcCollecting = 1;
    P_LOCK(gcMutex);
    MarkStack ms = {0};
    gc_mark_all(&ms);
    /* Phase 1: unlink unreachable objects from the GC lists and mark them as
       gone, so the destruction cascade ignores references to them. They are
       queued and destroyed independently in phase 2. */
    PValue **deadValues = NULL; size_t nDeadValues = 0, cDeadValues = 0;
    PEnv **deadEnvs = NULL; size_t nDeadEnvs = 0, cDeadEnvs = 0;
    PCell **deadCells = NULL; size_t nDeadCells = 0, cDeadCells = 0;
    PValue *v = gcValues;
    while (v) {
        PValue *next = v->gcNext;
        if (!v->gcMark) {
            gc_unlink_value(v);
            v->gcGone = 1;
            gcCollectedValues++;
            if (nDeadValues == cDeadValues) { cDeadValues = cDeadValues ? cDeadValues * 2 : 64; deadValues = (PValue **)xrealloc(deadValues, cDeadValues * sizeof(PValue *)); }
            deadValues[nDeadValues++] = v;
        } else v->gcMark = 0;
        v = next;
    }
    PEnv *e = gcEnvs;
    while (e) {
        PEnv *next = e->gcNext;
        if (!e->gcMark) {
            gc_unlink_env(e);
            e->gcGone = 1;
            gcCollectedEnvs++;
            if (nDeadEnvs == cDeadEnvs) { cDeadEnvs = cDeadEnvs ? cDeadEnvs * 2 : 32; deadEnvs = (PEnv **)xrealloc(deadEnvs, cDeadEnvs * sizeof(PEnv *)); }
            deadEnvs[nDeadEnvs++] = e;
        } else e->gcMark = 0;
        e = next;
    }
    PCell *c = gcCells;
    while (c) {
        PCell *next = c->gcNext;
        if (!c->gcMark) {
            gc_unlink_cell(c);
            c->gcGone = 1;
            gcCollectedCells++;
            if (nDeadCells == cDeadCells) { cDeadCells = cDeadCells ? cDeadCells * 2 : 64; deadCells = (PCell **)xrealloc(deadCells, cDeadCells * sizeof(PCell *)); }
            deadCells[nDeadCells++] = c;
        } else c->gcMark = 0;
        c = next;
    }
    /* Phase 1b: cut edges between dead objects. */
    for (size_t i = 0; i < nDeadValues; i++) gc_sever_value(deadValues[i]);
    for (size_t i = 0; i < nDeadEnvs; i++) gc_sever_env(deadEnvs[i]);
    for (size_t i = 0; i < nDeadCells; i++) gc_sever_cell(deadCells[i]);
    /* Phase 2: destroy each queued object once. */
    for (size_t i = 0; i < nDeadValues; i++) {
        DestroyWork w; work_init(&w);
        work_push(&w, 0, deadValues[i]);
        process_destroy_work(&w);
        work_dispose(&w);
    }
    for (size_t i = 0; i < nDeadEnvs; i++) {
        DestroyWork w; work_init(&w);
        work_push(&w, 1, deadEnvs[i]);
        process_destroy_work(&w);
        work_dispose(&w);
    }
    for (size_t i = 0; i < nDeadCells; i++) {
        DestroyWork w; work_init(&w);
        work_push(&w, 2, deadCells[i]);
        process_destroy_work(&w);
        work_dispose(&w);
    }
    free(deadValues); free(deadEnvs); free(deadCells);
    free(ms.values); free(ms.envs); free(ms.cells);
    gcCollections++;
    P_UNLOCK(gcMutex);
    gcCollecting = 0;
}
static void gc_maybe(void) {
    if (gcCollecting) return;
    /* Pace sweeps by tracked live set: cost per sweep is O(tracked), so
       triggering after O(tracked) allocations keeps it amortized O(1) and
       off allocation hot paths (bounded between 4k and 1M allocations). */
    int64_t thr = gcTracked + 4096;
    if (thr > 1048576) thr = 1048576;
    if (gcAllocSinceCollect < thr) return;
    if (insideTask) return;
    gcAllocSinceCollect = 0;
    gc_collect(0);
}

/* ============================ type() and stdlib ============================ */
static PValue typeNil = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"nil", 3, 4 } };
static PValue typeNumber = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"number", 6, 7 } };
static PValue typeBoolean = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"boolean", 7, 8 } };
static PValue typeString = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"string", 6, 7 } };
static PValue typeList = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"list", 4, 5 } };
static PValue typeMap = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"map", 3, 4 } };
static PValue typeFunction = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"function", 8, 9 } };
static PValue typeTask = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"task", 4, 5 } };
static PValue typeModule = { .tag = V_STRING, .rc = -1, .as.string = { (char *)"Module", 6, 7 } };
PValue *p_type_of(PValue *v) {
    if (p_value_is_tagged_int(v)) return &typeNumber;
    v = p_deref(v);
    switch (v ? tagof(v) : V_NIL) {
        case V_INT: case V_FLOAT: return &typeNumber;
        case V_BOOL: return &typeBoolean;
        case V_STRING: return &typeString;
        case V_LIST: return &typeList;
        case V_MAP: return &typeMap;
        case V_FUNCTION: return &typeFunction;
        case V_TASK: return &typeTask;
        case V_MODULE: return &typeModule;
        default: return &typeNil;
    }
}
PValue *p_type_of_int(long long v) { (void)v; return &typeNumber; }
int p_type_matches(PValue *v, const char *name) {
    if (p_value_is_tagged_int(v)) return strcmp(name, "number") == 0;
    v = p_deref(v);
    if (!name) return 0;
    switch (v ? tagof(v) : V_NIL) {
        case V_INT: case V_FLOAT: return strcmp(name, "number") == 0;
        case V_BOOL: return strcmp(name, "boolean") == 0;
        case V_STRING: return strcmp(name, "string") == 0;
        case V_LIST: return strcmp(name, "list") == 0;
        case V_MAP: return strcmp(name, "map") == 0;
        case V_FUNCTION: return strcmp(name, "function") == 0;
        case V_TASK: return strcmp(name, "task") == 0;
        case V_MODULE: return strcmp(name, "module") == 0 || strcmp(name, "Module") == 0;
        default: return strcmp(name, "nil") == 0;
    }
}

typedef struct { const char *start, *end; } TypeSpan;
static void type_space(const char **p, const char *end) { while (*p < end && (unsigned char)**p <= ' ') ++*p; }
static TypeSpan type_trim(TypeSpan t) { type_space(&t.start, t.end); while (t.end > t.start && (unsigned char)t.end[-1] <= ' ') --t.end; return t; }
static int type_eq(TypeSpan t, const char *name) {
    t = type_trim(t); size_t n = strlen(name); if ((size_t)(t.end-t.start) != n) return 0;
    for (size_t i=0;i<n;i++) { unsigned char c=(unsigned char)t.start[i]; if (c >= 'A' && c <= 'Z') c += 'a'-'A'; if (c != (unsigned char)name[i]) return 0; }
    return 1;
}
static const char *type_delim(TypeSpan t, char delim) {
    int depth=0; for (const char *p=t.start;p<t.end;p++) {
        if (*p=='<' || *p=='(') depth++;
        else if (*p=='>' || *p==')') depth--;
        else if (*p==delim && !depth) return p;
    } return NULL;
}
static int type_wrap(TypeSpan t, char open, char close) {
    if (t.start == t.end || *t.start != open || t.end[-1] != close) return 0;
    int depth=0; for (const char *p=t.start;p<t.end;p++) { if (*p==open) depth++; else if (*p==close && --depth==0) return p==t.end-1; }
    return 0;
}
static int type_generic(TypeSpan t, const char *name, TypeSpan *first, TypeSpan *second) {
    t=type_trim(t); const char *p=t.start; while (p<t.end && *p!='<' && *p!='(') ++p;
    if (!type_eq((TypeSpan){t.start,p}, name)) return 0;
    if (p==t.end || *p!='<' || t.end[-1]!='>') return 0;
    TypeSpan inner={p+1,t.end-1}; const char *comma=type_delim(inner, ',');
    if (first) *first=(TypeSpan){inner.start,comma?comma:inner.end};
    if (second) *second=comma?(TypeSpan){comma+1,inner.end}:(TypeSpan){inner.end,inner.end};
    return 1;
}
static int type_function(TypeSpan t, TypeSpan *params, TypeSpan *ret) {
    t=type_trim(t); const char *p=t.start; while (p<t.end && *p!='(') ++p;
    if (!type_eq((TypeSpan){t.start,p}, "function") || p==t.end || *p!='(') return 0;
    int depth=0; const char *close=NULL;
    for (const char *q=p;q<t.end;q++) { if (*q=='(') depth++; else if (*q==')' && --depth==0) { close=q; break; } }
    if (!close) return 0;
    *params=(TypeSpan){p+1,close}; *ret=(TypeSpan){close+1,t.end}; type_space(&ret->start,ret->end);
    if (ret->start<ret->end && *ret->start==':') ++ret->start; else *ret=(TypeSpan){t.end,t.end};
    return 1;
}
static int type_assignable(TypeSpan expected, TypeSpan actual, int depth) {
    expected=type_trim(expected); actual=type_trim(actual);
    if (depth>64 || type_eq(expected,"any") || type_eq(actual,"any")) return 1;
    if (type_wrap(expected,'(',')')) return type_assignable((TypeSpan){expected.start+1,expected.end-1},actual,depth+1);
    if (type_wrap(actual,'(',')')) return type_assignable(expected,(TypeSpan){actual.start+1,actual.end-1},depth+1);
    const char *sep=type_delim(actual,'|');
    if (sep) return type_assignable(expected,(TypeSpan){actual.start,sep},depth+1) && type_assignable(expected,(TypeSpan){sep+1,actual.end},depth+1);
    sep=type_delim(expected,'|');
    if (sep) return type_assignable((TypeSpan){expected.start,sep},actual,depth+1) || type_assignable((TypeSpan){sep+1,expected.end},actual,depth+1);
    if (type_eq(expected,"number") && (type_eq(actual,"int") || type_eq(actual,"integer") || type_eq(actual,"float") || type_eq(actual,"number"))) return 1;
    if (type_eq(expected,"float") && (type_eq(actual,"int") || type_eq(actual,"integer") || type_eq(actual,"float") || type_eq(actual,"number"))) return 1;
    TypeSpan ea,eb,aa,ab;
    if (type_generic(expected,"list",&ea,&eb) || type_generic(expected,"array",&ea,&eb)) {
        if (!(type_generic(actual,"list",&aa,&ab) || type_generic(actual,"array",&aa,&ab))) return 0;
        return type_assignable(ea,aa,depth+1);
    }
    if (type_generic(expected,"map",&ea,&eb)) {
        if (!type_generic(actual,"map",&aa,&ab)) return 0;
        return type_assignable(ea,aa,depth+1) && type_assignable(eb,ab,depth+1);
    }
    if (type_eq(expected,"function") || type_function(expected,&ea,&eb)) {
        if (type_eq(actual,"function")) return 1;
        if (!type_function(actual,&aa,&ab)) return 0;
        if (type_eq(expected,"function")) return 1;
        while (1) {
            const char *ec=type_delim(ea,','), *ac=type_delim(aa,',');
            TypeSpan ep={ea.start,ec?ec:ea.end}, ap={aa.start,ac?ac:aa.end};
            ep=type_trim(ep); ap=type_trim(ap);
            if (type_eq(ep,"...")) break;
            if (type_eq(ap,"...")) break;
            if (ep.start==ep.end || ap.start==ap.end) { if (ep.start!=ep.end || ap.start!=ap.end) return 0; break; }
            if (!type_assignable(ap,ep,depth+1)) return 0;
            if (!ec && !ac) break;
            if (!ec || !ac) { if (ec) { TypeSpan rest={ec+1,ea.end}; if (type_eq(rest,"...")) break; } if (ac) { TypeSpan rest={ac+1,aa.end}; if (type_eq(rest,"...")) break; } return 0; }
            ea.start=ec+1; aa.start=ac+1;
        }
        return eb.start==eb.end || ab.start==ab.end || type_assignable(eb,ab,depth+1);
    }
    if (expected.end-expected.start != actual.end-actual.start) return 0;
    for (const char *e=expected.start,*a=actual.start;e<expected.end;e++,a++) {
        unsigned char x=(unsigned char)*e,y=(unsigned char)*a; if (x>='A'&&x<='Z') x+='a'-'A'; if (y>='A'&&y<='Z') y+='a'-'A'; if (x!=y) return 0;
    }
    return 1;
}
static int type_matches(PValue *value, TypeSpan t, int depth) {
    t=type_trim(t); if (depth>64 || t.start==t.end || type_eq(t,"any")) return 1;
    if (type_wrap(t,'(',')')) return type_matches(value,(TypeSpan){t.start+1,t.end-1},depth+1);
    const char *sep=type_delim(t,'|'); if (sep) return type_matches(value,(TypeSpan){t.start,sep},depth+1) || type_matches(value,(TypeSpan){sep+1,t.end},depth+1);
    if (t.end-t.start>=2 && t.end[-1]=='?') return p_is_nil(value) || type_matches(value,(TypeSpan){t.start,t.end-1},depth+1);
    if (t.end-t.start>=2 && t.end[-2]=='[' && t.end[-1]==']') {
        if (!p_is_list(value)) return 0;
        TypeSpan elem={t.start,t.end-2};
        for (size_t i=0;i<value->as.list.len;i++) { PValue *v=list_get_fresh(value,(long long)i+1); int ok=type_matches(v,elem,depth+1); ref_or_release(v); if (!ok) return 0; } return 1;
    }
    if (type_eq(t,"nil") || type_eq(t,"void")) return p_is_nil(value);
    if (type_eq(t,"int") || type_eq(t,"integer")) return p_is_int(value);
    if (type_eq(t,"number") || type_eq(t,"float")) return p_is_int(value) || p_is_float(value);
    if (type_eq(t,"string")) return p_is_string(value);
    if (type_eq(t,"bool") || type_eq(t,"boolean")) return p_is_bool(value);
    if (type_eq(t,"task")) return value && tagof(value)==V_TASK;
    if (type_eq(t,"module")) return value && tagof(value)==V_MODULE;
    if (type_eq(t,"list") || type_eq(t,"array")) return p_is_list(value);
    if (type_eq(t,"map")) return p_is_map(value);
    if (type_eq(t,"function")) return p_is_function(value);
    TypeSpan elem, second;
    if (type_generic(t,"list",&elem,&second) || type_generic(t,"array",&elem,&second)) {
        if (!p_is_list(value)) return 0;
        if (type_eq(elem,"any")) return 1;
        for (size_t i=0;i<value->as.list.len;i++) {
            PValue *v=NULL; PValue temp={0};
            P_LOCK(valueMutex);
            if (i>=value->as.list.len) { P_UNLOCK(valueMutex); break; }
            if (value->as.list.storageKind==P_LIST_INT) v=raw_int(list_load_int(value,i));
            else if (value->as.list.storageKind==P_LIST_BOOL) v=p_bool(list_load_int(value,i)!=0);
            else if (value->as.list.storageKind==P_LIST_FLOAT) { temp.tag=V_FLOAT; temp.rc=-1; temp.as.real=list_load_float(value,i); v=&temp; }
            else v=ref_or_borrow(value->as.list.items[i]);
            P_UNLOCK(valueMutex);
            int ok=type_matches(v,elem,depth+1); if (v!=&temp) ref_or_release(v); if (!ok) return 0;
        }
        return 1;
    }
    if (type_generic(t,"map",&elem,&second)) {
        if (!p_is_map(value)) return 0;
        if (type_eq(elem,"any") && type_eq(second,"any")) return 1;
        size_t n=0; PValue **items=NULL;
        if (value->as.map.viewEnv) {
            n=(size_t)p_iter_count(value); if (n) items=(PValue **)xmalloc(n*2*sizeof(PValue *));
            for (size_t i=0;i<n;i++) { items[2*i]=iter_key_fresh(value,(long long)i); items[2*i+1]=iter_value_fresh(value,(long long)i); }
        } else {
            P_LOCK(valueMutex); n=value->as.map.len; if (n) items=(PValue **)xmalloc(n*2*sizeof(PValue *)); size_t i=0;
            for (Entry *e=value->as.map.first;e && i<n;e=e->next,i++) { items[2*i]=ref_or_borrow(e->keyValue); items[2*i+1]=ref_or_borrow(e->value); }
            n=i; P_UNLOCK(valueMutex);
        }
        int ok=1; for (size_t i=0;i<n;i++) { if (!type_matches(items[2*i],elem,depth+1) || !type_matches(items[2*i+1],second,depth+1)) { ok=0; break; } }
        for (size_t i=0;i<n;i++) { ref_or_release(items[2*i]); ref_or_release(items[2*i+1]); } free(items); return ok;
    }
    if (type_function(t,&elem,&second)) {
        if (!p_is_function(value)) return 0;
        const char *sig=value->as.function.signature;
        if (!sig || !*sig) return 1; /* builtins have no annotation metadata */
        return type_assignable(t,(TypeSpan){sig,sig+strlen(sig)},0);
    }
    /* Named/unknown descriptors retain dynamic comparison for native callers. */
    PValue *name=p_type_of(value); if (!name || !p_is_string(name)) return 0;
    return type_eq(t,name->as.string.data) || (t.end-t.start==name->as.string.len && !memcmp(t.start,name->as.string.data,(size_t)name->as.string.len));
}
static void check_descriptor(PValue *value, const char *desc) {
    if (!desc || !*desc) return;
    TypeSpan t={desc,desc+strlen(desc)};
    if (type_matches(value,t,0)) return;
    size_t n=strlen(desc); if (n>240) n=240;
    char msg[256]; snprintf(msg,sizeof msg,"expected %.*s",(int)n,desc); raise_error(P_ERR_TYPE,msg);
}
void p_check_type(PValue *value, const char *descriptor) { check_descriptor(p_deref(value), descriptor); }
void p_function_signature(PValue *value, const char *signature) { if (value && p_is_function(value)) value->as.function.signature=signature; }

/* Deep-freeze: mark `value` and every list/map/string reachable from it as
   immutable. Iterative (explicit worklist) so deeply nested const values
   cannot overflow the C stack; the frozen flag doubles as the visited
   marker, so cyclic structures terminate. References are never followed:
   freezing through a by-ref parameter would freeze the caller's variable.
   Globals-view maps are flagged but not descended into (their entries are
   live environment cells, not owned contents). */
void p_freeze(PValue *value) {
    if (!value || p_value_is_tagged_int(value) || value->rc < 0) return; /* immortal singletons and SMIs need no flag */
    PValue **stack = NULL;
    size_t len = 0, cap = 0;
    if (len == cap) { cap = cap ? cap * 2 : 64; stack = (PValue **)xrealloc(stack, cap * sizeof(PValue *)); }
    stack[len++] = value;
    while (len) {
        PValue *v = stack[--len];
        if (!v || p_value_is_tagged_int(v) || v->rc < 0 || v->frozen) continue;
        if (tagof(v) == V_REF) continue;
        v->frozen = 1;
        if (tagof(v) == V_LIST) {
            if (!v->as.list.storageKind) {
                for (size_t i = 0; i < v->as.list.len; i++) {
                    if (len == cap) { cap = cap ? cap * 2 : 64; stack = (PValue **)xrealloc(stack, cap * sizeof(PValue *)); }
                    stack[len++] = v->as.list.items[i];
                }
            }
        } else if (tagof(v) == V_MAP && !v->as.map.viewEnv) {
            for (Entry *e = v->as.map.first; e; e = e->next) {
                if (len + 2 > cap) { cap = cap ? cap * 2 : 64; while (len + 2 > cap) cap *= 2; stack = (PValue **)xrealloc(stack, cap * sizeof(PValue *)); }
                stack[len++] = e->keyValue;
                stack[len++] = e->value;
            }
        }
    }
    free(stack);
}

/* ---------- stdlib implementations ---------- */
static PValue *bi_range(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1 || n > 3) { raise_error(P_ERR_TYPE, "range expects one to three arguments"); return p_nil(); }
    long long start = 0, end = integer(p_deref(a[0])), step = 1;
    if (n >= 2) { start = end; end = integer(p_deref(a[1])); }
    if (n == 3) step = integer(p_deref(a[2]));
    if (step == 0) { raise_error(P_ERR_MATH, "range step cannot be zero"); return p_nil(); }
    PValue *items = raw_list();
    for (long long value = start; step > 0 ? value < end : value > end;) {
        list_add_long(items, value);
        if ((step > 0 && value > LLONG_MAX - step) || (step < 0 && value < LLONG_MIN - step)) break;
        value += step;
    }
    return own(items);
}
static PValue *bi_print(PEnv *e, int64_t n, PValue **a) { (void)e; return p_print_values(n, a); }
static PValue *bi_wait(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    double sec = n ? number(p_deref(a[0])) : 1.0;
    if (currentFiber) {
        /* Inside a fiber the OS thread belongs to the event loop:
           suspend this fiber instead of sleeping the thread, so other
           async tasks keep running during the wait. */
        if (sec > 0) p_fiber_sleep(sec);
        else p_fiber_yield();
        return p_nil();
    }
    if (!(sec > 0)) return p_nil();
#if defined(_WIN32)
    double remaining = sec * 1000.0;
    while (remaining > 0) {
        DWORD chunk = remaining > 60000.0 ? 60000 : (DWORD)(remaining + 0.5);
        Sleep(chunk);
        remaining -= (double)chunk;
    }
#else
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (int64_t)((sec - (double)ts.tv_sec) * 1000000000.0);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
#endif
    return p_nil();
}
static PValue *bi_input(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n) {
        PValue *prompt = p_deref(a[0]);
        if (prompt && tagof(prompt) == V_STRING) { fputs(prompt->as.string.data, stdout); fflush(stdout); }
    }
    /* Portable line reader (no getline dependency): growable buffer,
       stops at '\n' or EOF, strips one trailing '\r'. */
    size_t cap = 128, len = 0;
    char *line = (char *)xmalloc(cap);
    int c;
    while ((c = fgetc(stdin)) != EOF) {
        if (c == '\n') break;
        if (len + 1 >= cap) { cap *= 2; line = (char *)xrealloc(line, cap); }
        line[len++] = (char)c;
    }
    if (len > 0 && line[len - 1] == '\r') len--;
    line[len] = '\0';
    PValue *result = own(raw_string(line));
    free(line);
    return result;
}
static PValue *bi_clear(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n; (void)a;
    fputs("\033[2J\033[H", stdout);
    fflush(stdout);
    return p_nil();
}
static PValue *bi_exit(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    int code = n ? (int)integer(p_deref(a[0])) : 0;
    fflush(NULL);
    _exit(code);
}
static PValue *bi_len(PEnv *e, int64_t n, PValue **a) { (void)e; return own(raw_int(n ? p_count(p_deref(a[0])) : 0)); }
static PValue *bi_str(PEnv *e, int64_t n, PValue **a) { (void)e; return n ? p_to_string(a[0]) : own(raw_string("")); }
static PValue *bi_int(PEnv *e, int64_t n, PValue **a) { (void)e; return own(raw_int(n ? integer(p_deref(a[0])) : 0)); }
static PValue *bi_float(PEnv *e, int64_t n, PValue **a) { (void)e; return own(p_float(n ? number(p_deref(a[0])) : 0)); }
static PValue *bi_push(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n > 1) list_add_impl(p_deref(a[0]), p_deref(a[1]));
    return p_nil();
}
static PValue *bi_pop(PEnv *e, int64_t n, PValue **a) { (void)e; return p_list_pop(n ? p_deref(a[0]) : NULL); }
static PValue *bi_type(PEnv *e, int64_t n, PValue **a) { (void)e; return p_type_of(n ? a[0] : NULL); }
static PValue *bi_copy(PEnv *e, int64_t n, PValue **a) { (void)e; return n ? p_copy_value(p_deref(a[0])) : p_nil(); }
static PValue *bi_globals(PEnv *e, int64_t n, PValue **a) { (void)n; (void)a; return p_globals(e); }

static PValue *require_list(PValue *v, const char *who) {
    v = p_deref(v);
    if (!v || tagof(v) != V_LIST) {
        char msg[64]; snprintf(msg, sizeof msg, "%s expects a list", who);
        raise_error(P_ERR_TYPE, msg);
        return NULL;
    }
    return v;
}
static PValue *string_from_range(const char *s, size_t len) { return raw_string_len(s, (int64_t)len); }
static int pvalue_order(PValue *a, PValue *b) {
    a = p_deref(a); b = p_deref(b);
    if (!a) a = p_nil();
    if (!b) b = p_nil();
    int an = p_is_int(a) || tagof(a) == V_FLOAT;
    int bn = p_is_int(b) || tagof(b) == V_FLOAT;
    if (an && bn) { double x = number(a), y = number(b); return x < y ? -1 : x > y ? 1 : 0; }
    if (an) return -1;
    if (bn) return 1;
    if (tagof(a) == V_STRING && tagof(b) == V_STRING) return strcmp(a->as.string.data, b->as.string.data);
    static const int rank[] = {0,1,1,2,3,4,5,6,7};
    int ra = (tagof(a) >= 0 && tagof(a) <= V_REF) ? rank[tagof(a)] : 7;
    int rb = (tagof(b) >= 0 && tagof(b) <= V_REF) ? rank[tagof(b)] : 7;
    return ra < rb ? -1 : ra > rb ? 1 : 0;
}
static void pswap_val(PValue **x, PValue **y) { PValue *t = *x; *x = *y; *y = t; }
static void psort_values(PValue **a, int64_t n) {
    if (n < 2) return;
    if (n <= 24) {
        for (int64_t i = 1; i < n; i++) {
            PValue *k = a[i]; int64_t j = i - 1;
            while (j >= 0 && pvalue_order(a[j], k) > 0) { a[j + 1] = a[j]; j--; }
            a[j + 1] = k;
        }
        return;
    }
    int64_t m = n / 2;
    if (pvalue_order(a[m], a[0]) < 0) pswap_val(&a[m], &a[0]);
    if (pvalue_order(a[n-1], a[0]) < 0) pswap_val(&a[n-1], &a[0]);
    if (pvalue_order(a[n-1], a[m]) < 0) pswap_val(&a[n-1], &a[m]);
    PValue *pivot = a[m];
    int64_t i = 0, j = n - 1;
    for (;;) {
        while (pvalue_order(a[i], pivot) < 0) i++;
        while (pvalue_order(a[j], pivot) > 0) j--;
        if (i >= j) break;
        pswap_val(&a[i], &a[j]); i++; j--;
    }
    psort_values(a, j + 1);
    psort_values(a + i, n - i);
}
static void psort_longs(long long *a, int64_t n) {
    if (n < 2) return;
    if (n <= 24) {
        for (int64_t i = 1; i < n; i++) {
            long long k = a[i]; int64_t j = i - 1;
            while (j >= 0 && a[j] > k) { a[j + 1] = a[j]; j--; }
            a[j + 1] = k;
        }
        return;
    }
    int64_t m = n / 2;
    if (a[m] < a[0]) { long long t = a[m]; a[m] = a[0]; a[0] = t; }
    if (a[n-1] < a[0]) { long long t = a[n-1]; a[n-1] = a[0]; a[0] = t; }
    if (a[n-1] < a[m]) { long long t = a[n-1]; a[n-1] = a[m]; a[m] = t; }
    long long pivot = a[m];
    int64_t i = 0, j = n - 1;
    for (;;) {
        while (a[i] < pivot) i++;
        while (a[j] > pivot) j--;
        if (i >= j) break;
        long long t = a[i]; a[i] = a[j]; a[j] = t; i++; j--;
    }
    psort_longs(a, j + 1);
    psort_longs(a + i, n - i);
}
static void list_append_all(PValue *out, PValue *src) {
    long long n = p_count(src);
    for (long long i = 0; i < n; i++) {
        PValue *item = iter_value_fresh(src, i);
        list_add_impl(out, item);
        ref_or_release(item);
    }
}
static long long list_index_of(PValue *list, PValue *needle) {
    needle = p_deref(needle);
                if (list->as.list.storageKind == P_LIST_INT && needle && p_is_int(needle)) {
        long long want = integer(needle), n = p_count(list);
        for (long long i = 0; i < n; i++) if (list_load_int(list, (size_t)i) == want) return i + 1;
        return 0;
    }
    long long n = p_count(list);
    for (long long i = 0; i < n; i++) {
        PValue *item = list_get_fresh(list, i + 1);
        int hit = equal(item, needle);
        ref_or_release(item);
        if (hit) return i + 1;
    }
    return 0;
}
static PValue *bi_sort(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n;
    PValue *src = require_list(a[0], "sort");
    if (!src) return p_nil();
    PValue *out = raw_list();
    long long len = p_count(src);
    if (src->as.list.storageKind == P_LIST_INT) {
        long long *tmp = len ? (long long *)xmalloc((size_t)len * sizeof(long long)) : NULL;
        for (long long i = 0; i < len; i++) tmp[i] = list_load_int(src, (size_t)i);
        psort_longs(tmp, (int64_t)len);
        for (long long i = 0; i < len; i++) list_add_long(out, tmp[i]);
        free(tmp);
    } else {
        PValue **tmp = len ? (PValue **)xmalloc((size_t)len * sizeof(PValue *)) : NULL;
        for (long long i = 0; i < len; i++) tmp[i] = ref_or_borrow(iter_value_fresh(src, i)); /* temp owned refs */
        psort_values(tmp, (int64_t)len);
        for (long long i = 0; i < len; i++) { list_add_impl(out, tmp[i]); ref_or_release(tmp[i]); }
        free(tmp);
    }
    return own(out);
}
static PValue *bi_reverse(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n;
    PValue *src = require_list(a[0], "reverse");
    if (!src) return p_nil();
    PValue *out = raw_list();
    long long len = p_count(src);
    for (long long i = len; i >= 1; i--) {
        PValue *item = list_get_fresh(src, i);
        list_add_impl(out, item);
        ref_or_release(item);
    }
    return own(out);
}
static PValue *bi_slice(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "slice");
    if (!src) return p_nil();
    long long len = p_count(src);
    long long from = n > 1 ? integer(p_deref(a[1])) : 1;
    long long to = n > 2 ? integer(p_deref(a[2])) : len;
    if (from < 1) from = 1;
    if (to > len) to = len;
    PValue *out = raw_list();
    for (long long i = from; i <= to; i++) {
        PValue *item = list_get_fresh(src, i);
        list_add_impl(out, item);
        ref_or_release(item);
    }
    return own(out);
}
static PValue *bi_concat(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "concat expects two lists or two strings"); return p_nil(); }
    PValue *x = p_deref(a[0]), *y = p_deref(a[1]);
    if (x && tagof(x) == V_STRING && y && tagof(y) == V_STRING) return own(concat_impl(x, y));
    if (x && tagof(x) == V_LIST && y && tagof(y) == V_LIST) {
        PValue *out = raw_list();
        list_append_all(out, x);
        list_append_all(out, y);
        return own(out);
    }
    raise_error(P_ERR_TYPE, "concat expects two lists or two strings");
    return p_nil();
}
static PValue *bi_indexOf(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) return p_nil();
    PValue *x = p_deref(a[0]);
    if (x && tagof(x) == V_STRING) {
        PValue *nd = to_string_fresh(a[1]);
        const char *hit = strstr(x->as.string.data, string_data(nd));
        PValue *r = hit ? own(raw_int((long long)(hit - x->as.string.data) + 1)) : p_nil();
        ref_or_release(nd);
        return r;
    }
    if (x && tagof(x) == V_LIST) {
        long long idx = list_index_of(x, a[1]);
        return idx ? own(raw_int(idx)) : p_nil();
    }
    return p_nil();
}
static PValue *bi_has(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) return p_bool(0);
    PValue *x = p_deref(a[0]);
    if (x && tagof(x) == V_MAP) {
        if (x->as.map.viewEnv) {
            PValue *k = to_string_fresh(a[1]);
            int found = env_find_any(x->as.map.viewEnv, string_data(k)) != NULL;
            ref_or_release(k);
            return p_bool(found);
        }
        P_LOCK(valueMutex);
        int found = map_find_key(x, p_deref(a[1])) != NULL;
        P_UNLOCK(valueMutex);
        return p_bool(found);
    }
    if (x && tagof(x) == V_LIST) return p_bool(list_index_of(x, a[1]) > 0);
    return p_bool(0);
}
static PValue *bi_join(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "join");
    if (!src) return p_nil();
    PValue *sep = n > 1 ? to_string_fresh(a[1]) : raw_string("");
    PValue *out = raw_string_len("", 0);
    long long count = p_count(src);
    for (long long i = 0; i < count; i++) {
        if (i > 0) string_append_raw(out, string_data(sep), string_size(sep));
        PValue *v = iter_value_fresh(src, i);
        PValue *sv = to_string_fresh(v);
        string_append_raw(out, string_data(sv), string_size(sv));
        ref_or_release(sv);
        ref_or_release(v);
    }
    ref_or_release(sep);
    return own(out);
}
static PValue *bi_map_fn(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "map");
    if (!src) return p_nil();
    if (n < 2) { raise_error(P_ERR_TYPE, "map expects a list and a function"); return p_nil(); }
    PValue *fn = a[1];
    PValue *out = raw_list();
    long long count = p_count(src);
    for (long long i = 0; i < count; i++) {
        PValue *item = iter_value_fresh(src, i);
        PValue *argv[1] = { item };
        int64_t m = p_mark();
        PValue *r = p_call(fn, 1, argv);
        list_add_impl(out, r);
        p_pop(m);
        ref_or_release(item);
    }
    return own(out);
}
static PValue *bi_filter(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "filter");
    if (!src) return p_nil();
    if (n < 2) { raise_error(P_ERR_TYPE, "filter expects a list and a function"); return p_nil(); }
    PValue *fn = a[1];
    PValue *out = raw_list();
    long long count = p_count(src);
    for (long long i = 0; i < count; i++) {
        PValue *item = iter_value_fresh(src, i);
        PValue *argv[1] = { item };
        int64_t m = p_mark();
        int keep = p_truthy(p_call(fn, 1, argv));
        if (keep) list_add_impl(out, item);
        p_pop(m);
        ref_or_release(item);
    }
    return own(out);
}
static PValue *bi_reduce(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "reduce");
    if (!src) return p_nil();
    if (n < 3) { raise_error(P_ERR_TYPE, "reduce expects a list, a function and an initial value"); return p_nil(); }
    PValue *fn = a[1];
    PValue *acc = ref_or_borrow(p_deref(a[2])); /* owned, unregistered */
    long long count = p_count(src);
    for (long long i = 0; i < count; i++) {
        PValue *item = iter_value_fresh(src, i);
        PValue *argv[2] = { acc, item };
        int64_t m = p_mark();
        PValue *r = p_call(fn, 2, argv);
        PValue *next = ref_or_borrow(r);
        p_pop(m);
        ref_or_release(acc);
        acc = next;
        ref_or_release(item);
    }
    return own(acc);
}
static PValue *bi_any(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "any");
    if (!src) return p_nil();
    if (n < 2) { raise_error(P_ERR_TYPE, "any expects a list and a function"); return p_nil(); }
    PValue *fn = a[1];
    long long count = p_count(src);
    for (long long i = 0; i < count; i++) {
        PValue *item = iter_value_fresh(src, i);
        PValue *argv[1] = { item };
        int64_t m = p_mark();
        int truth = p_truthy(p_call(fn, 1, argv));
        p_pop(m);
        ref_or_release(item);
        if (truth) return p_bool(1);
    }
    return p_bool(0);
}
static PValue *bi_all(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "all");
    if (!src) return p_nil();
    if (n < 2) { raise_error(P_ERR_TYPE, "all expects a list and a function"); return p_nil(); }
    PValue *fn = a[1];
    long long count = p_count(src);
    for (long long i = 0; i < count; i++) {
        PValue *item = iter_value_fresh(src, i);
        PValue *argv[1] = { item };
        int64_t m = p_mark();
        int truth = p_truthy(p_call(fn, 1, argv));
        p_pop(m);
        ref_or_release(item);
        if (!truth) return p_bool(0);
    }
    return p_bool(1);
}
static PValue *bi_sum(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n;
    PValue *src = require_list(a[0], "sum");
    if (!src) return p_nil();
    long long len = p_count(src);
    if (src->as.list.storageKind == P_LIST_INT) {
        unsigned long long s = 0;
        for (long long i = 0; i < len; i++) s += (unsigned long long)list_load_int(src, (size_t)i);
        return own(raw_int((long long)s));
    }
    unsigned long long si = 0;
    double d = 0;
    int seenFloat = 0;
    for (long long i = 0; i < len; i++) {
        PValue *v = list_get_fresh(src, i + 1);
        if (!seenFloat && v && p_is_int(v)) si += (unsigned long long)integer(v);
        else {
            if (!seenFloat) { seenFloat = 1; d = (double)(long long)si; }
            d += number(v);
        }
        ref_or_release(v);
    }
    return seenFloat ? own(p_float(d)) : own(raw_int((long long)si));
}
static PValue *bi_min(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) return p_nil();
    PValue *first = p_deref(a[0]);
    if (n == 1 && first && tagof(first) == V_LIST) {
        long long count = p_count(first);
        if (count < 1) return p_nil();
        PValue *best = iter_value_fresh(first, 0);
        for (long long i = 1; i < count; i++) {
            PValue *v = iter_value_fresh(first, i);
            if (pvalue_order(v, best) < 0) { ref_or_release(best); best = v; }
            else ref_or_release(v);
        }
        return own(best);
    }
    PValue *best = p_deref(a[0]);
    for (long long i = 1; i < n; i++) if (pvalue_order(a[i], best) < 0) best = p_deref(a[i]);
    return own(ref_or_borrow(best));
}
static PValue *bi_max(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) return p_nil();
    PValue *first = p_deref(a[0]);
    if (n == 1 && first && tagof(first) == V_LIST) {
        long long count = p_count(first);
        if (count < 1) return p_nil();
        PValue *best = iter_value_fresh(first, 0);
        for (long long i = 1; i < count; i++) {
            PValue *v = iter_value_fresh(first, i);
            if (pvalue_order(v, best) > 0) { ref_or_release(best); best = v; }
            else ref_or_release(v);
        }
        return own(best);
    }
    PValue *best = p_deref(a[0]);
    for (long long i = 1; i < n; i++) if (pvalue_order(a[i], best) > 0) best = p_deref(a[i]);
    return own(ref_or_borrow(best));
}
static PValue *bi_keys(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n;
    PValue *x = p_deref(a[0]);
    if (!x || (tagof(x) != V_LIST && tagof(x) != V_MAP)) { raise_error(P_ERR_TYPE, "keys expects a list or map"); return p_nil(); }
    PValue *out = raw_list();
    long long count = p_count(x);
    for (long long i = 0; i < count; i++) {
        PValue *k = iter_key_fresh(x, i);
        list_add_impl(out, k);
        ref_or_release(k);
    }
    return own(out);
}
static PValue *bi_values(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n;
    PValue *x = p_deref(a[0]);
    if (!x || (tagof(x) != V_LIST && tagof(x) != V_MAP)) { raise_error(P_ERR_TYPE, "values expects a list or map"); return p_nil(); }
    PValue *out = raw_list();
    long long count = p_count(x);
    for (long long i = 0; i < count; i++) {
        PValue *v = iter_value_fresh(x, i);
        list_add_impl(out, v);
        ref_or_release(v);
    }
    return own(out);
}
static PValue *bi_delete(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "delete expects a map and a key"); return p_nil(); }
    PValue *m = p_deref(a[0]);
    if (!m || tagof(m) != V_MAP) { raise_error(P_ERR_TYPE, "delete expects a map"); return p_nil(); }
    if (m->as.map.viewEnv) { raise_error(P_ERR_TYPE, "cannot delete from the globals view"); return p_nil(); }
    check_not_frozen(m);
    PValue *key = p_deref(a[1]);
    return own(map_delete_entry(m, key));
}
static PValue *bi_merge(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "merge expects two maps"); return p_nil(); }
    PValue *x = p_deref(a[0]), *y = p_deref(a[1]);
    if (!x || tagof(x) != V_MAP || !y || tagof(y) != V_MAP) { raise_error(P_ERR_TYPE, "merge expects two maps"); return p_nil(); }
    PValue *out = raw_map();
    for (int which = 0; which < 2; which++) {
        PValue *m = which == 0 ? x : y;
        long long count = p_count(m);
        for (long long i = 0; i < count; i++) {
            PValue *k = iter_key_fresh(m, i);
            PValue *v = iter_value_fresh(m, i);
            map_set_value(out, k, v);
            ref_or_release(k);
            ref_or_release(v);
        }
    }
    return own(out);
}
static PValue *bi_get(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "get expects a container and a key"); return p_nil(); }
    PValue *c = p_deref(a[0]), *k = p_deref(a[1]);
    PValue *dflt = n > 2 ? p_deref(a[2]) : p_nil();
    if (c && tagof(c) == V_MAP) {
        if (c->as.map.viewEnv) {
            PValue *ks = to_string_fresh(k);
            EnvEntry *hit = env_find_any(c->as.map.viewEnv, string_data(ks));
            PValue *r = hit ? own(ref_or_borrow(cell_get_borrowed(hit->cell))) : own(ref_or_borrow(dflt));
            ref_or_release(ks);
            return r;
        }
        P_LOCK(valueMutex);
        Entry *hit = map_find_key(c, k);
        PValue *r = hit ? ref_or_borrow(hit->value) : ref_or_borrow(dflt);
        P_UNLOCK(valueMutex);
        return own(r);
    }
    if (c && tagof(c) == V_LIST) {
        long long idx = integer(k), len = p_count(c);
        if (idx >= 1 && idx <= len) return own(list_get_fresh(c, idx));
        return own(ref_or_borrow(dflt));
    }
    if (c && tagof(c) == V_STRING) {
        long long idx = integer(k), len = string_size(c);
        if (idx >= 1 && idx <= len) return own(string_from_range(c->as.string.data + idx - 1, 1));
        return own(ref_or_borrow(dflt));
    }
    return own(ref_or_borrow(dflt));
}
static PValue *bi_split(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "split expects a string and a separator"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    PValue *sepv = to_string_fresh(a[1]);
    const char *s = string_data(sv), *sep = string_data(sepv);
    PValue *out = raw_list();
    if (!*sep) {
        for (const char *p = s; *p; p++) {
            PValue *ch = string_from_range(p, 1);
            list_add_impl(out, ch);
            ref_or_release(ch);
        }
    } else {
        size_t seplen = strlen(sep);
        const char *p = s;
        for (;;) {
            const char *hit = strstr(p, sep);
            if (!hit) {
                PValue *tail = raw_string(p);
                list_add_impl(out, tail);
                ref_or_release(tail);
                break;
            }
            PValue *part = string_from_range(p, (size_t)(hit - p));
            list_add_impl(out, part);
            ref_or_release(part);
            p = hit + seplen;
        }
    }
    ref_or_release(sv);
    ref_or_release(sepv);
    return own(out);
}
static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }
static PValue *bi_trim(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "trim expects a string"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    const char *s = string_data(sv);
    int64_t len = string_size(sv), start = 0, end = len;
    while (start < end && is_space(s[start])) start++;
    while (end > start && is_space(s[end - 1])) end--;
    PValue *r = string_from_range(s + start, (size_t)(end - start));
    ref_or_release(sv);
    return own(r);
}
static PValue *bi_replace(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 3) { raise_error(P_ERR_TYPE, "replace expects a string, a pattern and a replacement"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    PValue *fv = to_string_fresh(a[1]);
    PValue *tv = to_string_fresh(a[2]);
    const char *s = string_data(sv), *from = string_data(fv), *to = string_data(tv);
    PValue *out = raw_string_len("", 0);
    if (!*from) string_append_raw(out, s, string_size(sv));
    else {
        size_t fromlen = strlen(from);
        const char *p = s;
        for (;;) {
            const char *hit = strstr(p, from);
            if (!hit) { string_append_raw(out, p, (int64_t)strlen(p)); break; }
            string_append_raw(out, p, (int64_t)(hit - p));
            string_append_raw(out, to, string_size(tv));
            p = hit + fromlen;
        }
    }
    ref_or_release(sv);
    ref_or_release(fv);
    ref_or_release(tv);
    return own(out);
}
static PValue *bi_startsWith(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "startsWith expects two strings"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]), *pv = to_string_fresh(a[1]);
    size_t sl = (size_t)string_size(sv), pl = (size_t)string_size(pv);
    int ok = sl >= pl && memcmp(string_data(sv), string_data(pv), pl) == 0;
    ref_or_release(sv);
    ref_or_release(pv);
    return p_bool(ok);
}
static PValue *bi_endsWith(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "endsWith expects two strings"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]), *pv = to_string_fresh(a[1]);
    size_t sl = (size_t)string_size(sv), pl = (size_t)string_size(pv);
    int ok = sl >= pl && memcmp(string_data(sv) + (sl - pl), string_data(pv), pl) == 0;
    ref_or_release(sv);
    ref_or_release(pv);
    return p_bool(ok);
}
static PValue *bi_case(PEnv *e, int64_t n, PValue **a, int upper) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "case conversion expects a string"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    PValue *out = raw_string_len(string_data(sv), string_size(sv));
    for (int64_t i = 0; i < out->as.string.len; i++) {
        char c = out->as.string.data[i];
        if (upper && c >= 'a' && c <= 'z') out->as.string.data[i] = (char)(c - 32);
        if (!upper && c >= 'A' && c <= 'Z') out->as.string.data[i] = (char)(c + 32);
    }
    ref_or_release(sv);
    return own(out);
}
static PValue *bi_toLower(PEnv *e, int64_t n, PValue **a) { return bi_case(e, n, a, 0); }
static PValue *bi_toUpper(PEnv *e, int64_t n, PValue **a) { return bi_case(e, n, a, 1); }
static PValue *bi_repeat(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "repeat expects a string and a count"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    long long times = integer(p_deref(a[1]));
    int64_t len = string_size(sv);
    PValue *out = raw_string_len("", 0);
    if (times > 0 && len) {
        if ((unsigned long long)len * (unsigned long long)times > (unsigned long long)INT64_MAX - 1) {
            ref_or_release(sv);
            raise_error(P_ERR_MEMORY, "repeat result too large");
            return p_nil();
        }
        string_reserve(out, (int64_t)(len * times));
        for (long long i = 0; i < times; i++) string_append_raw(out, string_data(sv), len);
    }
    ref_or_release(sv);
    return own(out);
}
static PValue *bi_substring(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "substring expects a string"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    long long len = string_size(sv);
    long long from = n > 1 ? integer(p_deref(a[1])) : 1;
    long long to = n > 2 ? integer(p_deref(a[2])) : len;
    if (from < 1) from = 1;
    if (to > len) to = len;
    PValue *r = from <= to ? string_from_range(string_data(sv) + from - 1, (size_t)(to - from + 1)) : raw_string_len("", 0);
    ref_or_release(sv);
    return own(r);
}
static PValue *bi_ord(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "ord expects a string"); return p_nil(); }
    PValue *sv = to_string_fresh(a[0]);
    long long len = string_size(sv);
    long long idx = n > 1 ? integer(p_deref(a[1])) : 1;
    PValue *r = (idx >= 1 && idx <= len) ? own(raw_int((unsigned char)string_data(sv)[idx - 1])) : p_nil();
    ref_or_release(sv);
    return r;
}
static PValue *bi_chr(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "chr expects a number"); return p_nil(); }
    long long code = integer(p_deref(a[0]));
    if (code < 0 || code > 255) { raise_error(P_ERR_TYPE, "chr expects a number from 0 to 255"); return p_nil(); }
    char s[2]; s[0] = (char)(unsigned char)code; s[1] = '\0';
    return own(raw_string(s));
}
static PValue *bi_abs(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "abs expects a number"); return p_nil(); }
    PValue *v = p_deref(a[0]);
    if (v && p_is_int(v)) {
        long long x = integer(v);
        if (x >= 0) return own(ref_or_borrow(v));
        return own(raw_int((long long)(0ULL - (unsigned long long)x)));
    }
    return own(p_float(fabs(number(v))));
}
static PValue *bi_floor(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "floor expects a number"); return p_nil(); }
    PValue *v = p_deref(a[0]);
    if (v && p_is_int(v)) return own(ref_or_borrow(v));
    double d = number(v);
    if (!isfinite(d) || fabs(d) >= 9.2e18) return own(p_float(d));
    return own(raw_int((long long)floor(d)));
}
static PValue *bi_ceil(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "ceil expects a number"); return p_nil(); }
    PValue *v = p_deref(a[0]);
    if (v && p_is_int(v)) return own(ref_or_borrow(v));
    double d = number(v);
    if (!isfinite(d) || fabs(d) >= 9.2e18) return own(p_float(d));
    return own(raw_int((long long)ceil(d)));
}
static PValue *bi_round(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "round expects a number"); return p_nil(); }
    PValue *v = p_deref(a[0]);
    if (v && p_is_int(v)) return own(ref_or_borrow(v));
    double d = number(v);
    if (!isfinite(d) || fabs(d) >= 9.2e18) return own(p_float(d));
    return own(raw_int((long long)round(d)));
}
static PValue *bi_sqrt(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "sqrt expects a number"); return p_nil(); }
    return own(p_float(sqrt(number(p_deref(a[0])))));
}
static PValue *bi_pow(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "pow expects two numbers"); return p_nil(); }
    return own(p_float(pow(number(p_deref(a[0])), number(p_deref(a[1])))));
}

/* ============================ builtins registry ============================ */
static void install(PEnv *env, const char *name, PFunction fn, int64_t params, const char *refFlags) {
    PValue *f = raw_function(fn, env, refFlags, params, 0);
    p_env_define(env, name, f);
    ref_or_release(f);
}
PValue *p_memory_stats(void) {
    gcAllocSinceCollect = 0;
    gc_collect(1);
    PValue *m = raw_map();
    int64_t values = 0;
    for (PValue *v = gcValues; v; v = v->gcNext) values++;
    int64_t envs = 0;
    for (PEnv *e = gcEnvs; e; e = e->gcNext) envs++;
    PValue *tmp;
    tmp = raw_int(values); map_set_string(m, "liveObjects", tmp); ref_or_release(tmp);
    tmp = raw_int(envs); map_set_string(m, "liveEnvironments", tmp); ref_or_release(tmp);
    tmp = raw_int(gcCollections); map_set_string(m, "collections", tmp); ref_or_release(tmp);
    tmp = raw_int(gcCollectedValues); map_set_string(m, "collectedObjects", tmp); ref_or_release(tmp);
    tmp = raw_int(gcCollectedEnvs); map_set_string(m, "collectedEnvironments", tmp); ref_or_release(tmp);
    return own(m);
}
static PValue *bi_memoryStats(PEnv *e, int64_t n, PValue **a) { (void)e; (void)n; (void)a; return p_memory_stats(); }
static PValue *bi_warn(PEnv *e, int64_t n, PValue **a) { (void)e; return p_warn_fn(n, a); }
static PValue *bi_error(PEnv *e, int64_t n, PValue **a) { (void)e; return p_error_fn(n, a); }
static PValue *bi_throw(PEnv *e, int64_t n, PValue **a) { (void)e; return p_throw_fn(n, a); }
void p_install_builtins(PEnv *env) {
    if (!globalEnv) globalEnv = retain_env(env);
    install(env, "range", bi_range, 0, "");
    install(env, "print", bi_print, 0, "");
    install(env, "puts", bi_print, 0, "");
    install(env, "len", bi_len, 0, "");
    install(env, "str", bi_str, 0, "");
    install(env, "int", bi_int, 0, "");
    install(env, "float", bi_float, 0, "");
    install(env, "push", bi_push, 2, "10");
    install(env, "pop", bi_pop, 1, "1");
    install(env, "type", bi_type, 0, "");
    install(env, "copy", bi_copy, 1, "");
    install(env, "globals", bi_globals, 0, "");
    install(env, "wait", bi_wait, 1, "");
    install(env, "input", bi_input, 1, "");
    install(env, "clear", bi_clear, 0, "");
    install(env, "exit", bi_exit, 1, "");
    install(env, "sort", bi_sort, 1, "");
    install(env, "reverse", bi_reverse, 1, "");
    install(env, "slice", bi_slice, 3, "");
    install(env, "concat", bi_concat, 2, "");
    install(env, "indexOf", bi_indexOf, 2, "");
    install(env, "has", bi_has, 2, "");
    install(env, "join", bi_join, 2, "");
    install(env, "map", bi_map_fn, 2, "");
    install(env, "filter", bi_filter, 2, "");
    install(env, "reduce", bi_reduce, 3, "");
    install(env, "any", bi_any, 2, "");
    install(env, "all", bi_all, 2, "");
    install(env, "sum", bi_sum, 1, "");
    install(env, "min", bi_min, 1, "");
    install(env, "max", bi_max, 1, "");
    install(env, "keys", bi_keys, 1, "");
    install(env, "values", bi_values, 1, "");
    install(env, "delete", bi_delete, 2, "");
    install(env, "merge", bi_merge, 2, "");
    install(env, "get", bi_get, 3, "");
    install(env, "split", bi_split, 2, "");
    install(env, "trim", bi_trim, 1, "");
    install(env, "replace", bi_replace, 3, "");
    install(env, "startsWith", bi_startsWith, 2, "");
    install(env, "endsWith", bi_endsWith, 2, "");
    install(env, "toLower", bi_toLower, 1, "");
    install(env, "toUpper", bi_toUpper, 1, "");
    install(env, "repeat", bi_repeat, 2, "");
    install(env, "substring", bi_substring, 3, "");
    install(env, "ord", bi_ord, 2, "");
    install(env, "chr", bi_chr, 1, "");
    install(env, "abs", bi_abs, 1, "");
    install(env, "floor", bi_floor, 1, "");
    install(env, "ceil", bi_ceil, 1, "");
    install(env, "round", bi_round, 1, "");
    install(env, "sqrt", bi_sqrt, 1, "");
    install(env, "pow", bi_pow, 2, "");
    install(env, "warn", bi_warn, 0, "");
    install(env, "error", bi_error, 0, "");
    install(env, "throw", bi_throw, 0, "");
    install(env, "memoryStats", bi_memoryStats, 0, "");
    PValue *errorTypes = p_error_types(); /* registered on this stack; also held by env */
    p_env_define(env, "ErrorType", errorTypes);
}

/* ============================ extensions ============================ */
void p_extension_register(const char *name, PValue *function) {
    P_LOCK(extensionMutex);
    for (Extension *e = extensions; e; e = e->next) {
        if (!strcmp(e->name, name)) {
            ref_or_release(e->function);
            e->function = ref_or_borrow(function);
            P_UNLOCK(extensionMutex);
            return;
        }
    }
    Extension *e = (Extension *)xmalloc(sizeof(Extension));
    e->name = copy_cstr(name);
    e->function = ref_or_borrow(function);
    e->next = extensions;
    extensions = e;
    P_UNLOCK(extensionMutex);
}
PValue *p_extension_call(PValue *receiverRef, const char *name, int64_t argc, PValue **argv) {
    P_LOCK(extensionMutex);
    PValue *function = NULL;
    for (Extension *e = extensions; e; e = e->next) {
        if (!strcmp(e->name, name)) { function = e->function; break; }
    }
    PValue *fn = function ? ref_or_borrow(function) : NULL;
    P_UNLOCK(extensionMutex);
    if (!fn) { raise_error(P_ERR_TYPE, "unknown extension method"); return p_nil(); }
    own(fn);
    PValue **args = (PValue **)xmalloc((size_t)(argc + 1) * sizeof(PValue *));
    res_push(thread_state(), RES_FREE, args);
    args[0] = receiverRef;
    for (int64_t i = 0; i < argc; i++) args[i + 1] = argv[i];
    return p_call(fn, argc + 1, args);
}

/* ============================ inline caches ============================ */
PValue *p_ic_index(PValue *obj, const char *key, MapIC *ic) {

    profile_add(&profCallIcIndex, 1);
    profile_add(&profICIndex, 1);
    if (obj && tagof(obj) == V_MAP && !obj->as.map.viewEnv) {
        if (obj->as.map.shape) {
            /* Shape-keyed fast path: the cached (shape, slot) pair is valid
               across every record of the same shape, so the per-row cost
               collapses to one pointer compare instead of a key scan. This
               mirrors the inlined assembly fast path: a lock-free borrowed
               read retained via p_own_borrowed (no valueMutex taken). */
            if (ic->shape == obj->as.map.shape && ic->slot >= 0) {
                Entry *e = obj->as.map.slots[ic->slot];
                if (e) return p_own_borrowed(e->value);
            }
            P_LOCK(valueMutex);
            Shape *s = obj->as.map.shape;
            int64_t slot = shape_slot(s, key);
            if (slot >= 0) {
                ic->shape = s; ic->slot = slot;
                ic->map = obj; ic->entry = obj->as.map.slots[slot]; ic->gen = obj->as.map.gen;
                PValue *v = ic->entry ? ref_or_borrow(ic->entry->value) : NULL;
                P_UNLOCK(valueMutex);
                if (!v) { PValue *bk = own(raw_string(key ? key : "")); PValue *r = index_fresh(obj, bk); return own(r); }
                return own(v);
            }
            /* key absent from this shape: fall back to generic scan */
            ic->shape = NULL; ic->slot = -1;
            Entry *e = map_find_string(obj, key);
            ic->map = obj; ic->entry = e; ic->gen = obj->as.map.gen;
            PValue *v = e ? ref_or_borrow(e->value) : NULL;
            P_UNLOCK(valueMutex);
            if (!v) { PValue *bk = own(raw_string(key ? key : "")); PValue *r = index_fresh(obj, bk); return own(r); }
            return own(v);
        }
        /* Generic (unshaped) map: original per-map inline cache. */
        P_LOCK(valueMutex);
        if (ic->map == obj && ic->entry && ic->gen == obj->as.map.gen) {
            PValue *v = ref_or_borrow(ic->entry->value);
            P_UNLOCK(valueMutex);
            return own(v);
        }
        Entry *e = map_find_string(obj, key);
        ic->shape = NULL; ic->slot = -1;
        ic->map = obj; ic->entry = e; ic->gen = obj->as.map.gen;
        PValue *v = e ? ref_or_borrow(e->value) : NULL;
        P_UNLOCK(valueMutex);
        if (!v) { PValue *bk = own(raw_string(key ? key : "")); PValue *r = index_fresh(obj, bk); return own(r); }
        return own(v);
    }
    return p_index_string(obj, key);
}
PValue *p_ic_field(PValue *obj, const char *key, MapIC *ic) {

    profile_add(&profCallIcField, 1);
    profile_add(&profICField, 1);
    if (obj && tagof(obj) == V_MAP && !obj->as.map.viewEnv && strcmp(key, "count")) {
        if (obj->as.map.shape) {
            if (ic->shape == obj->as.map.shape && ic->slot >= 0) {
                Entry *e = obj->as.map.slots[ic->slot];
                if (e) return p_own_borrowed(e->value);
            }
            P_LOCK(valueMutex);
            Shape *s = obj->as.map.shape;
            int64_t slot = shape_slot(s, key);
            if (slot >= 0) {
                ic->shape = s; ic->slot = slot;
                ic->map = obj; ic->entry = obj->as.map.slots[slot]; ic->gen = obj->as.map.gen;
                PValue *v = ic->entry ? ref_or_borrow(ic->entry->value) : NULL;
                P_UNLOCK(valueMutex);
                if (!v) return own(field_fresh(obj, key));
                return own(v);
            }
            ic->shape = NULL; ic->slot = -1;
            Entry *e = map_find_string(obj, key);
            ic->map = obj; ic->entry = e; ic->gen = obj->as.map.gen;
            PValue *v = e ? ref_or_borrow(e->value) : NULL;
            P_UNLOCK(valueMutex);
            if (!v) return own(field_fresh(obj, key));
            return own(v);
        }
        P_LOCK(valueMutex);
        if (ic->map == obj && ic->entry && ic->gen == obj->as.map.gen) {
            PValue *v = ref_or_borrow(ic->entry->value);
            P_UNLOCK(valueMutex);
            return own(v);
        }
        Entry *e = map_find_string(obj, key);
        ic->shape = NULL; ic->slot = -1;
        ic->map = obj; ic->entry = e; ic->gen = obj->as.map.gen;
        PValue *v = e ? ref_or_borrow(e->value) : NULL;
        P_UNLOCK(valueMutex);
        if (!v) return own(field_fresh(obj, key));
        return own(v);
    }
    return p_field(obj, key);
}
PValue *p_own_cached(PValue *value) { return p_own_borrowed(value); }

/* ============================ shutdown / init ============================ */


/* ============================ built-in math module ============================ */
/* Registered in p_init under the key "math", so `import math from "math"`
   (and named imports from "math") resolve to it whenever the driver finds
   no file by that name. The driver keeps its own copy of the export list
   for compile-time checking — keep the two in sync. Several exports are
   the very functions installed as globals (sqrt, pow, ...) so behavior
   matches exactly; the rest are thin libm wrappers in the same style. */

static uint64_t rngState[4];
static int rngSeeded;

static uint64_t rng_rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

static uint64_t rng_splitmix64(uint64_t *state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static void rng_seed(uint64_t seed) {
    uint64_t s = seed;
    for (int i = 0; i < 4; i++) rngState[i] = rng_splitmix64(&s);
    rngSeeded = 1;
}

static void rng_ensure_seeded(void) {
    uint64_t s;
    if (rngSeeded) return;
    s = (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ULL;
#if defined(_WIN32)
    s ^= (uint64_t)GetCurrentProcessId() << 32;
#else
    s ^= (uint64_t)getpid() << 32;
#endif
    s ^= (uint64_t)(uintptr_t)rngState;
    s ^= (uint64_t)clock() << 17;
    rng_seed(s ^ (uint64_t)time(NULL) * 2654435761ULL);
}

static uint64_t rng_next(void) {
    /* xoshiro256** */
    uint64_t *s = rngState;
    uint64_t t = s[1] << 17;
    uint64_t result = rng_rotl(s[1] * 5, 7) * 9;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = rng_rotl(s[3], 45);
    return result;
}

static long long rng_int_range(long long lo, long long hi) {
    /* Uniform in [lo, hi] inclusive (Lemire's method with rejection). */
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1ULL;
    uint64_t x, l;
    __uint128_t m;
    if (span == 0) return (long long)rng_next(); /* full-range wrap edge */
    x = rng_next();
    m = (__uint128_t)x * span;
    l = (uint64_t)m;
    if (l < span) {
        uint64_t t = (0ULL - span) % span;
        while (l < t) {
            x = rng_next();
            m = (__uint128_t)x * span;
            l = (uint64_t)m;
        }
    }
    return lo + (long long)(m >> 64);
}

static long long math_bound_int(PValue *v, const char *message) {
    double d = number(p_deref(v));
    if (!isfinite(d) || d != floor(d)) { raise_error(P_ERR_TYPE, message); return 0; }
    if (d < -9.0e18 || d > 9.0e18) { raise_error(P_ERR_MATH, message); return 0; }
    return (long long)d;
}

static PValue *bi_math_random(PEnv *e, int64_t n, PValue **a) {
    /* random() -> float in [0, 1); random(m) -> int in [1, m];
       random(m, n) -> int in [m, n] (all bounds inclusive). */
    long long lo = 1, hi = 0;
    (void)e;
    if (n > 2) { raise_error(P_ERR_TYPE, "math.random expects zero to two arguments"); return p_nil(); }
    if (n == 1) {
        hi = math_bound_int(a[0], "math.random upper bound must be an integer");
        if (hi < 1) { raise_error(P_ERR_MATH, "math.random upper bound must be at least 1"); return p_nil(); }
    } else if (n == 2) {
        lo = math_bound_int(a[0], "math.random bounds must be integers");
        hi = math_bound_int(a[1], "math.random bounds must be integers");
        if (lo > hi) { raise_error(P_ERR_MATH, "math.random lower bound exceeds upper bound"); return p_nil(); }
    }
    P_LOCK(valueMutex);
    rng_ensure_seeded();
    if (n == 0) {
        double d = (double)(rng_next() >> 11) * (1.0 / 9007199254740992.0);
        P_UNLOCK(valueMutex);
        return own(p_float(d));
    }
    {
        long long r = rng_int_range(lo, hi);
        P_UNLOCK(valueMutex);
        return own(p_int(r));
    }
}

static PValue *bi_math_randomseed(PEnv *e, int64_t n, PValue **a) {
    double d;
    int64_t seed;
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "math.randomseed expects a seed number"); return p_nil(); }
    d = number(p_deref(a[0]));
    if (!isfinite(d)) { raise_error(P_ERR_TYPE, "math.randomseed expects a finite number"); return p_nil(); }
    seed = (d >= -9.0e18 && d <= 9.0e18) ? (int64_t)d : 0;
    P_LOCK(valueMutex);
    rng_seed((uint64_t)seed);
    P_UNLOCK(valueMutex);
    return p_nil();
}

#define MATH_UNARY(funcname, libm) \
    static PValue *bi_math_##funcname(PEnv *e, int64_t n, PValue **a) { \
        (void)e; \
        if (n < 1) { raise_error(P_ERR_TYPE, #funcname " expects a number"); return p_nil(); } \
        return own(p_float(libm(number(p_deref(a[0]))))); \
    }
MATH_UNARY(sin, sin)
MATH_UNARY(cos, cos)
MATH_UNARY(tan, tan)
MATH_UNARY(asin, asin)
MATH_UNARY(acos, acos)
MATH_UNARY(atan, atan)
MATH_UNARY(exp, exp)
MATH_UNARY(log, log)
MATH_UNARY(log10, log10)
#undef MATH_UNARY

static PValue *bi_math_atan2(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 2) { raise_error(P_ERR_TYPE, "atan2 expects two numbers"); return p_nil(); }
    return own(p_float(atan2(number(p_deref(a[0])), number(p_deref(a[1])))));
}

/* ============================ time module ============================ */
/* A small, dependency-free wall/monotonic clock and calendar helper, available
   without importing `raw`. Mirrors the convenience of `raw.os` time functions
   but is always linked into the runtime. */

static double time_wall(void) {
#if defined(_WIN32)
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    const unsigned long long epochDelta = 116444736000000000ULL; /* 100-ns between 1601 and 1970 */
    if (t < epochDelta) return 0.0;
    return (double)(t - epochDelta) / 1e7;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

static double time_mono(void) {
#if defined(_WIN32)
    LARGE_INTEGER c, f;
    if (!QueryPerformanceFrequency(&f) || f.QuadPart == 0) return 0.0;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

/* If a numeric argument is present use it as the epoch (seconds); otherwise
   fall back to the current wall-clock time. */
static double time_opt_epoch(PValue **a, int64_t n) {
    if (n > 0) {
        PValue *v = p_deref(a[0]);
        if (v && (tagof(v) == V_INT || tagof(v) == V_FLOAT)) return number(v);
    }
    return time_wall();
}

static PValue *bi_time_now(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n; (void)a;
    return p_float(time_wall());
}
static PValue *bi_time_mono(PEnv *e, int64_t n, PValue **a) {
    (void)e; (void)n; (void)a;
    return p_float(time_mono());
}
/* time.sleep reuses the global wait() implementation (handles fibers too). */
static PValue *bi_time_utc(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    double epoch = time_opt_epoch(a, n);
    time_t t = (time_t)epoch;
    struct tm tmv;
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    PValue *map = p_map();
    p_index_set_string(map, "year", p_int((long long)tmv.tm_year + 1900));
    p_index_set_string(map, "month", p_int((long long)tmv.tm_mon + 1));
    p_index_set_string(map, "day", p_int((long long)tmv.tm_mday));
    p_index_set_string(map, "hour", p_int((long long)tmv.tm_hour));
    p_index_set_string(map, "minute", p_int((long long)tmv.tm_min));
    p_index_set_string(map, "second", p_int((long long)tmv.tm_sec));
    p_index_set_string(map, "wday", p_int((long long)tmv.tm_wday));   /* 0 = Sunday */
    p_index_set_string(map, "yday", p_int((long long)tmv.tm_yday));   /* 0-based */
    return map;
}
static PValue *bi_time_local(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    double epoch = time_opt_epoch(a, n);
    time_t t = (time_t)epoch;
    struct tm tmv;
#if defined(_WIN32)
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    PValue *map = p_map();
    p_index_set_string(map, "year", p_int((long long)tmv.tm_year + 1900));
    p_index_set_string(map, "month", p_int((long long)tmv.tm_mon + 1));
    p_index_set_string(map, "day", p_int((long long)tmv.tm_mday));
    p_index_set_string(map, "hour", p_int((long long)tmv.tm_hour));
    p_index_set_string(map, "minute", p_int((long long)tmv.tm_min));
    p_index_set_string(map, "second", p_int((long long)tmv.tm_sec));
    p_index_set_string(map, "wday", p_int((long long)tmv.tm_wday));
    p_index_set_string(map, "yday", p_int((long long)tmv.tm_yday));
    return map;
}
static PValue *bi_time_dateString(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    double epoch = time_opt_epoch(a, n);
    time_t t = (time_t)epoch;
    struct tm tmv;
#if defined(_WIN32)
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[64];
    size_t r = strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tmv);
    return p_string_len(buf, (int64_t)r);
}
static PValue *bi_time_format(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "time.format: expects (format[, epoch])"); return p_nil(); }
    PValue *f = p_deref(a[0]);
    if (!f || tagof(f) != V_STRING) { raise_error(P_ERR_TYPE, "time.format: format must be a string"); return p_nil(); }
    double epoch = time_wall();
    if (n > 1) { PValue *v = p_deref(a[1]); if (v && (tagof(v) == V_INT || tagof(v) == V_FLOAT)) epoch = number(v); }
    time_t t = (time_t)epoch;
    struct tm tmv;
#if defined(_WIN32)
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[256];
    size_t r = strftime(buf, sizeof buf, string_data(f), &tmv);
    if (r == 0) { raise_error(P_ERR_TYPE, "time.format: format produced no output (empty or too large)"); return p_nil(); }
    return p_string_len(buf, (int64_t)r);
}
static PValue *bi_time_parse(PEnv *e, int64_t n, PValue **a) {
    (void)e;
    if (n < 1) { raise_error(P_ERR_TYPE, "time.parse: expects a date string"); return p_nil(); }
    PValue *sv = p_deref(a[0]);
    if (!sv || tagof(sv) != V_STRING) { raise_error(P_ERR_TYPE, "time.parse: expects a date string"); return p_nil(); }
    const char *p = string_data(sv);
    struct tm tmv;
    memset(&tmv, 0, sizeof tmv);
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (sscanf(p, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s) >= 3 ||
        sscanf(p, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) >= 3) {
        tmv.tm_year = y - 1900; tmv.tm_mon = mo - 1; tmv.tm_mday = d;
        tmv.tm_hour = h; tmv.tm_min = mi; tmv.tm_sec = s; tmv.tm_isdst = -1;
        time_t t = mktime(&tmv);
        if (t == (time_t)-1) { raise_error(P_ERR_TYPE, "time.parse: invalid date"); return p_nil(); }
        return p_float((double)t);
    }
    raise_error(P_ERR_TYPE, "time.parse: expected 'YYYY-MM-DD[ HH:MM:SS]'");
    return p_nil();
}
static PValue *builtin_time_init(PEnv *env, int64_t argc, PValue **argv) {
    (void)argc; (void)argv;
    install(env, "now", bi_time_now, 0, "");
    install(env, "monotonic", bi_time_mono, 0, "");
    install(env, "sleep", bi_wait, 1, "");
    install(env, "utc", bi_time_utc, 0, "");
    install(env, "local", bi_time_local, 0, "");
    install(env, "format", bi_time_format, 1, "");
    install(env, "dateString", bi_time_dateString, 0, "");
    install(env, "parse", bi_time_parse, 1, "");
    return p_nil();
}

static PValue *builtin_math_init(PEnv *env, int64_t argc, PValue **argv) {
    (void)argc; (void)argv;
    p_env_define(env, "PI", p_float(3.14159265358979323846));
    p_env_define(env, "E", p_float(2.71828182845904523536));
    p_env_define(env, "TAU", p_float(6.28318530717958647692));
    install(env, "sqrt", bi_sqrt, 1, "");
    install(env, "pow", bi_pow, 2, "");
    install(env, "abs", bi_abs, 1, "");
    install(env, "floor", bi_floor, 1, "");
    install(env, "ceil", bi_ceil, 1, "");
    install(env, "round", bi_round, 1, "");
    install(env, "min", bi_min, 1, "");
    install(env, "max", bi_max, 1, "");
    install(env, "sin", bi_math_sin, 1, "");
    install(env, "cos", bi_math_cos, 1, "");
    install(env, "tan", bi_math_tan, 1, "");
    install(env, "asin", bi_math_asin, 1, "");
    install(env, "acos", bi_math_acos, 1, "");
    install(env, "atan", bi_math_atan, 1, "");
    install(env, "atan2", bi_math_atan2, 2, "");
    install(env, "exp", bi_math_exp, 1, "");
    install(env, "log", bi_math_log, 1, "");
    install(env, "log10", bi_math_log10, 1, "");
    install(env, "random", bi_math_random, 0, "");
    install(env, "randomseed", bi_math_randomseed, 1, "");
    return p_nil();
}

/* ============================ modules ============================ */
/* Every module of the program (Piskra and native) is registered by
   generated glue before the entry module runs. A module has two
   environments: the module env (all top-level bindings, parented to the
   global env) and the exports env (only exported names). Exported names
   share one binding cell between the two envs, created up front from the
   registered export list, so importers can bind the cell before the
   module finishes initializing (cycles) and always observe live values.
   The module value wraps the exports env; field/index access on it is
   own-entries-only, which is what enforces privacy. */

static ModuleEntry *module_find(const char *key) {
    for (ModuleEntry *e = moduleList; e; e = e->next)
        if (!strcmp(e->key, key)) return e;
    return NULL;
}

static const char *module_display_name(PValue *v) {
    if (!v || tagof(v) != V_MODULE || !v->as.module.exports) return "";
    for (ModuleEntry *e = moduleList; e; e = e->next)
        if (e->exportsEnv == v->as.module.exports) return e->display;
    return "";
}

static PValue *module_find_borrowed(PValue *c, const char *key) {
    EnvEntry *e;
    if (!c || tagof(c) != V_MODULE || !key) return NULL;
    e = env_find_local(c->as.module.exports, key);
    return e ? cell_get_borrowed(e->cell) : NULL;
}

static PValue *module_no_export(PValue *c, const char *key) {
    char buf[1024];
    const char *disp = module_display_name(c);
    snprintf(buf, sizeof buf, "module '%s' has no export '%s'", disp, key ? key : "?");
    if (c && tagof(c) == V_MODULE && c->as.module.exports) {
        int64_t total = 0;
        size_t len = strlen(buf);
        const char *sep = " (exports: ";
        size_t seplen = strlen(sep);
        for (EnvEntry *e = (EnvEntry *)c->as.module.exports->first; e; e = e->next) total++;
        if (len + seplen + 2 < sizeof(buf)) {
            int64_t shown = 0;
            memcpy(buf + len, sep, seplen); len += seplen; buf[len] = '\0';
            for (EnvEntry *e = (EnvEntry *)c->as.module.exports->first; e && shown < 8; e = e->next) {
                int m = snprintf(buf + len, sizeof(buf) - len, "%s%s", shown ? ", " : "", e->key);
                if (m < 0) break;
                len += (size_t)m;
                if (len >= sizeof(buf)) { len = sizeof(buf) - 1; break; }
                shown++;
            }
            snprintf(buf + len, sizeof(buf) - len, "%s", total > shown ? ", ...)" : ")");
        }
    }
    raise_error(P_ERR_TYPE, buf);
    return p_nil();
}

static PValue *module_get_fresh(PValue *c, const char *key) {
    PValue *v = module_find_borrowed(c, key);
    if (v) return ref_or_borrow(v);
    return module_no_export(c, key);
}

static void module_set(PValue *c, const char *key, PValue *value) {
    (void)value;
    if (!c || tagof(c) != V_MODULE || !key) return;
    /* Namespaces are read-only views: assigning through one would rewrite
       the exporting module's bindings (including its consts) behind its
       back. The exporter itself writes via its own environment cells. */
    char buf[1024];
    snprintf(buf, sizeof buf, "cannot assign to '%s' of module '%s': module namespaces are immutable",
             key, module_display_name(c));
    raise_error(P_ERR_TYPE, buf);
}

PCell *p_env_own_cell(PEnv *env, const char *name) {
    EnvEntry *e;
    PCell *cell = NULL;
    if (!env || !name) return NULL;
    P_LOCK(envMutex);
    e = env_find_local(env, name);
    if (e) cell = retain_cell(e->cell);
    P_UNLOCK(envMutex);
    return cell;
}

void p_env_define_cell(PEnv *env, const char *name, PCell *cell) {
    EnvEntry *e;
    if (!env || !name || !cell) return;
    P_LOCK(envMutex);
    e = env_find_local(env, name);
    if (e) {
        PCell *old = e->cell;
        e->cell = retain_cell(cell);
        P_UNLOCK(envMutex);
        if (old) release_cell_impl(old);
        return;
    }
    env_add(env, name, 1, retain_cell(cell));
    P_UNLOCK(envMutex);
}

static void module_precreate_cells(ModuleEntry *entry) {
    const char *p = entry->exportsCsv;
    if (!p) return;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len) {
            char *name = (char *)xmalloc(len + 1);
            PCell *cell;
            memcpy(name, p, len);
            name[len] = '\0';
            cell = make_cell_untracked();
            cell->initPending = 1;
            cell->initName = copy_cstr(name);
            p_env_define_cell(entry->moduleEnv, name, cell);
            p_env_define_cell(entry->exportsEnv, name, cell);
            release_cell_impl(cell);
            free(name);
        }
        if (!comma) break;
        p = comma + 1;
    }
}

static PValue *module_load(ModuleEntry *entry, int guarded) {
    int64_t mark;
    P_LOCK(moduleMutex); /* recursive: nested requires re-enter on this thread */
    PValue *closure, *result = NULL;
    if (entry->state == 2) { PValue *r = ref_or_borrow(entry->initResult ? entry->initResult : p_nil()); P_UNLOCK(moduleMutex); return r; }
    if (entry->state == 1) { P_UNLOCK(moduleMutex); return ref_or_borrow(p_nil()); } /* cycle: init in progress */
    /* Everything created here lands on this thread's resource stack; the
       registry keeps its own retains and the pop releases the temporaries
       (exactly one release per registered reference). */
    mark = p_mark();
    entry->moduleEnv = retain_env(p_env_new(globalEnv));
    entry->exportsEnv = retain_env(p_env_new(NULL));
    module_precreate_cells(entry);
    entry->value = new_value(V_MODULE);
    entry->value->as.module.exports = retain_env(entry->exportsEnv);
    entry->state = 1;
    if (entry->isShared && !entry->initFn) {
        /* First require of a shared-library module: load it now and take
           its registration entry point. The handle stays open for the
           process lifetime (module code may be called at any time). */
        PFunction fn = NULL;
        char buf[1024];
#if defined(_WIN32)
        HMODULE handle = LoadLibraryA(entry->sharedPath);
        if (!handle) {
            snprintf(buf, sizeof buf, "cannot load shared module '%s' from '%s' (system error %lu)",
                     entry->display, entry->sharedPath, (unsigned long)GetLastError());
            raise_error(P_ERR_IO, buf);
        }
        entry->sharedHandle = (void *)handle;
        fn = (PFunction)(void *)GetProcAddress(handle, entry->sharedSymbol);
#else
        void *handle;
        dlerror(); /* clear any stale error */
        handle = dlopen(entry->sharedPath, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            const char *err = dlerror();
            snprintf(buf, sizeof buf, "cannot load shared module '%s' from '%s': %s",
                     entry->display, entry->sharedPath, err ? err : "unknown error");
            raise_error(P_ERR_IO, buf);
        }
        entry->sharedHandle = handle;
        fn = (PFunction)(void *)dlsym(handle, entry->sharedSymbol);
#endif
        if (!fn) {
            snprintf(buf, sizeof buf, "shared module '%s' does not export '%s'", entry->display, entry->sharedSymbol);
            raise_error(P_ERR_IO, buf);
        }
        entry->initFn = fn;
    }
    closure = p_function(entry->initFn, entry->isNative || entry->isShared ? entry->exportsEnv : entry->moduleEnv, "", 0, 0, 0);
    if (guarded) {
        PValue *error = NULL;
        if (call_guarded(closure, 0, NULL, &result, &error)) {
            report_error(error);
            if (error) ref_or_release(error);
            fflush(NULL);
            exit(1);
        }
        if (!result) result = p_nil();
    } else {
        PValue *error = NULL;
        if (call_guarded(closure, 0, NULL, &result, &error)) {
            entry->state = 0; /* init failed: a later require may retry */
            P_UNLOCK(moduleMutex);
            if (error && error->rc >= 0) raise_value_owned(error);
            raise_error(P_ERR_USER, "module initialization failed");
        }
        if (!result) result = p_nil();
    }
    entry->initResult = ref_or_borrow(result);
    entry->state = 2;
    p_pop(mark);
    { PValue *loaded = ref_or_borrow(entry->initResult); P_UNLOCK(moduleMutex); return loaded; }
}

static ModuleEntry *module_lookup_or_raise(const char *key) {
    ModuleEntry *e = NULL;
    P_LOCK(valueMutex);
    e = module_find(key ? key : "");
    P_UNLOCK(valueMutex);
    if (!e) {
        char buf[256];
        snprintf(buf, sizeof buf, "unknown module '%s'", key ? key : "?");
        raise_error(P_ERR_IO, buf);
    }
    return e;
}

void p_module_register(const char *key, const char *display, PFunction initFn, const char *exportsCsv, int64_t isNative) {
    ModuleEntry *entry;
    if (!key || !initFn) return;
    P_LOCK(valueMutex);
    if (module_find(key)) { P_UNLOCK(valueMutex); return; }
    entry = (ModuleEntry *)xmalloc(sizeof(ModuleEntry));
    memset(entry, 0, sizeof(*entry));
    entry->key = copy_cstr(key);
    entry->display = copy_cstr(display && *display ? display : key);
    entry->initFn = initFn;
    entry->exportsCsv = copy_cstr(exportsCsv ? exportsCsv : "");
    entry->isNative = isNative ? 1 : 0;
    entry->next = moduleList;
    moduleList = entry;
    P_UNLOCK(valueMutex);
}

void p_module_register_shared(const char *key, const char *display, const char *path, const char *symbol, const char *exportsCsv) {
    ModuleEntry *entry;
    if (!key || !path || !symbol) return;
    P_LOCK(valueMutex);
    if (module_find(key)) { P_UNLOCK(valueMutex); return; }
    entry = (ModuleEntry *)xmalloc(sizeof(ModuleEntry));
    memset(entry, 0, sizeof(*entry));
    entry->key = copy_cstr(key);
    entry->display = copy_cstr(display && *display ? display : key);
    entry->exportsCsv = copy_cstr(exportsCsv ? exportsCsv : "");
    entry->isShared = 1;
    entry->sharedPath = copy_cstr(path);
    entry->sharedSymbol = copy_cstr(symbol);
    entry->next = moduleList;
    moduleList = entry;
    P_UNLOCK(valueMutex);
}

PValue *p_require(const char *key) {
    ModuleEntry *entry = module_lookup_or_raise(key);
    PValue *result = module_load(entry, 0);
    if (result) ref_or_release(result);
    return own(ref_or_borrow(entry->value));
}

PValue *p_module_run(const char *key) {
    ModuleEntry *entry = module_lookup_or_raise(key);
    return own(module_load(entry, 1));
}

void p_module_bind(PValue *module, const char *origName, PEnv *env, const char *alias) {
    PCell *cell;
    if (!module || tagof(module) != V_MODULE) {
        raise_error(P_ERR_TYPE, "import expects a module value");
        return;
    }
    cell = p_env_own_cell(module->as.module.exports, origName);
    if (!cell) { module_no_export(module, origName); return; }
    p_env_define_cell(env, alias, cell);
    release_cell_impl(cell);
}

/* Re-export an origin module's binding under an alias in this module's
   exports environment (same shared cell: live binding, cycle-safe). */
void p_module_reexport(PValue *module, const char *origName, PEnv *exportsEnv, const char *alias) {
    PCell *cell;
    if (!module || tagof(module) != V_MODULE || !exportsEnv || !alias) {
        raise_error(P_ERR_TYPE, "re-export expects a module value");
        return;
    }
    cell = p_env_own_cell(module->as.module.exports, origName);
    if (!cell) { module_no_export(module, origName); return; }
    p_env_define_cell(exportsEnv, alias, cell);
    release_cell_impl(cell);
}

PEnv *p_module_exports_env(PEnv *moduleEnv) {
    PEnv *result = NULL;
    P_LOCK(valueMutex);
    for (ModuleEntry *e = moduleList; e; e = e->next) {
        if (e->moduleEnv == moduleEnv) { result = e->exportsEnv; break; }
    }
    P_UNLOCK(valueMutex);
    return result;
}

static void modules_shutdown(void) {
    while (moduleList) {
        ModuleEntry *e = moduleList;
        moduleList = e->next;
        if (e->value && e->value->rc >= 0) ref_or_release(e->value);
        if (e->initResult && e->initResult->rc >= 0) ref_or_release(e->initResult);
        if (e->moduleEnv) release_env_impl(e->moduleEnv);
        if (e->exportsEnv) release_env_impl(e->exportsEnv);
        free(e->key);
        free(e->display);
        free(e->exportsCsv);
        free(e->sharedPath);
        free(e->sharedSymbol);
        free(e);
    }
}

void p_shutdown(void) {
    if (insideTask) return;
    shuttingDown = 1;
    pool_stop_begin(); /* workers drain queued jobs, then exit */
    P_LOCK(taskMutex);
    PTask *task = tasks;
    P_UNLOCK(taskMutex);
    while (task) {
        PTask *next = task->next;
        join_task(task);
        pthread_cond_destroy(&task->completed);
        pthread_mutex_destroy(&task->mutex);
        if (task->function) ref_or_release(task->function);
        if (task->result) ref_or_release(task->result);
        if (task->error) ref_or_release(task->error);
        for (int64_t i = 0; i < task->argc; i++) if (task->args[i]) ref_or_release(task->args[i]);
        free(task->args);
        free(task);
        task = next;
    }
    P_LOCK(taskMutex);
    tasks = NULL;
    P_UNLOCK(taskMutex);
    pool_stop();
    event_loop_stop();
    for (Extension *ex = extensions; ex; ex = ex->next) {
        free(ex->name);
        if (ex->function) ref_or_release(ex->function);
    }
    Extension *ex = extensions;
    while (ex) { Extension *nx = ex->next; free(ex); ex = nx; }
    extensions = NULL;
    ThreadState *st = t_state;
    if (st) {
        pop_to(0, 0);
        if (st->flowValue) { ref_or_release(st->flowValue); st->flowValue = NULL; }
        st->flowKind = 0;
    }
    modules_shutdown();
    if (globalEnv) { release_env_impl(globalEnv); globalEnv = NULL; }
    gcAllocSinceCollect = 0;
    gc_collect(1);
    gc_collect(1); /* second pass catches anything released during the first sweep */
    slabs_free_orphans();
    shuttingDown = 0;
    if (runtimeProfileEnabled) {
        fprintf(stderr, "Piskra runtime profile:\n");
        fprintf(stderr, "  alloc_calls=%llu requested_bytes=%llu retains=%llu releases=%llu\n",
                __atomic_load_n(&profAllocCalls, __ATOMIC_RELAXED),
                __atomic_load_n(&profAllocBytes, __ATOMIC_RELAXED),
                __atomic_load_n(&profRetains, __ATOMIC_RELAXED),
                __atomic_load_n(&profReleases, __ATOMIC_RELAXED));
        fprintf(stderr, "  ops: add=%llu sub=%llu mul=%llu div=%llu mod=%llu neg=%llu\n",
                __atomic_load_n(&profOpAdd, __ATOMIC_RELAXED),
                __atomic_load_n(&profOpSub, __ATOMIC_RELAXED),
                __atomic_load_n(&profOpMul, __ATOMIC_RELAXED),
                __atomic_load_n(&profOpDiv, __ATOMIC_RELAXED),
                __atomic_load_n(&profOpMod, __ATOMIC_RELAXED),
                __atomic_load_n(&profOpNeg, __ATOMIC_RELAXED));
        fprintf(stderr, "  map: find_key=%llu find_string=%llu ic_index=%llu ic_field=%llu\n",
                __atomic_load_n(&profMapFindKey, __ATOMIC_RELAXED),
                __atomic_load_n(&profMapFindString, __ATOMIC_RELAXED),
                __atomic_load_n(&profICIndex, __ATOMIC_RELAXED),
                __atomic_load_n(&profICField, __ATOMIC_RELAXED));
        fprintf(stderr, "  strhash: compute=%llu hit=%llu\n",
                __atomic_load_n(&profHashStrCompute, __ATOMIC_RELAXED),
                __atomic_load_n(&profHashStrHit, __ATOMIC_RELAXED));
        fprintf(stderr, "  string: concat=%llu compare=%llu   gc: runs=%llu collected_values=%lld\n",
                __atomic_load_n(&profStrConcat, __ATOMIC_RELAXED),
                __atomic_load_n(&profStrCmp, __ATOMIC_RELAXED),
                __atomic_load_n(&profGcRuns, __ATOMIC_RELAXED),
                (long long)gcCollectedValues);
        fprintf(stderr, "  calls: env_store=%llu ic_index=%llu ic_field=%llu index=%llu index_int=%llu index_str=%llu field=%llu index_set=%llu index_set_int=%llu index_set_str=%llu concat=%llu\n",
                __atomic_load_n(&profCallEnvStore, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIcIndex, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIcField, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIndex, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIndexInt, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIndexStr, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallField, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIndexSet, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIndexSetInt, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallIndexSetStr, __ATOMIC_RELAXED),
                __atomic_load_n(&profCallConcat, __ATOMIC_RELAXED));
        fprintf(stderr, "  real (non-SMI) retains=%llu releases=%llu   [of %llu/%llu total calls]\n",
                __atomic_load_n(&profRetainsReal, __ATOMIC_RELAXED),
                __atomic_load_n(&profReleasesReal, __ATOMIC_RELAXED),
                __atomic_load_n(&profRetains, __ATOMIC_RELAXED),
                __atomic_load_n(&profReleases, __ATOMIC_RELAXED));
    }
}
static void init_recursive_mutex(pthread_mutex_t *m) {
    pthread_mutexattr_t attr;
#if !defined(_WIN32)
    pthread_mutex_destroy(m);
#endif
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
}
/* Program command-line arguments, captured by generated main() so the
   raw.os module can expose them. Copied once; first call wins. */
static int64_t progArgc = 0;
static char **progArgv = NULL;
void p_set_argv(int argc, char **argv) {
    if (progArgv) return;
    progArgc = argc;
    progArgv = (char **)malloc(sizeof(char *) * (size_t)(argc > 0 ? argc : 1));
    if (!progArgv) { progArgc = 0; return; }
    for (int64_t i = 0; i < argc; i++) {
        const char *s = (argv && argv[i]) ? argv[i] : "";
        size_t n = strlen(s) + 1;
        progArgv[i] = (char *)malloc(n);
        if (progArgv[i]) memcpy(progArgv[i], s, n);
    }
}

PValue *p_program_argv_list(void) {
    PValue *list = raw_list();
    for (int64_t i = 0; i < progArgc; i++)
        list_add_impl(list, own(raw_string(progArgv[i] ? progArgv[i] : "")));
    return own(list);
}

#ifdef PISKRA_RAW_MEMORY
extern void piskra_register_raw_builtin(void);
#endif
#ifdef PISKRA_FS_MODULE
extern void piskra_register_fs_builtin(void);
#endif
#ifdef PISKRA_JSON_MODULE
extern void piskra_register_json_builtin(void);
#endif
#ifdef PISKRA_REQUESTS_MODULE
extern void piskra_register_requests_builtin(void);
#endif
#ifdef PISKRA_CRYPTO_MODULE
extern void piskra_register_crypto_builtin(void);
#endif
#ifdef PISKRA_REGEX_MODULE
extern void piskra_register_regex_builtin(void);
#endif
void p_init(void) {
    if (initRegistered) return;
    init_recursive_mutex(&valueMutex);
    init_recursive_mutex(&envMutex);
    init_recursive_mutex(&gcMutex);
    init_recursive_mutex(&moduleMutex);
    p_module_register("math", "math", builtin_math_init,
                      "PI,E,TAU,sqrt,pow,abs,floor,ceil,round,sin,cos,tan,asin,acos,atan,atan2,exp,log,log10,min,max,random,randomseed", 1);
    p_module_register("time", "time", builtin_time_init,
                      "now,monotonic,sleep,utc,local,format,dateString,parse", 1);
#ifdef PISKRA_RAW_MEMORY
    /* The C++ `raw` module (runtime/raw_memory.cpp) is linked in by the
       driver only when the program imports "raw". */
    piskra_register_raw_builtin();
#endif
#ifdef PISKRA_FS_MODULE
    piskra_register_fs_builtin();
#endif
#ifdef PISKRA_JSON_MODULE
    piskra_register_json_builtin();
#endif
#ifdef PISKRA_REQUESTS_MODULE
    piskra_register_requests_builtin();
#endif
#ifdef PISKRA_CRYPTO_MODULE
    piskra_register_crypto_builtin();
#endif
#ifdef PISKRA_REGEX_MODULE
    piskra_register_regex_builtin();
#endif
    const char *profile = getenv("PISKRA_PROFILE_RUNTIME");
    runtimeProfileEnabled = profile && profile[0] && strcmp(profile, "0") != 0;
    initRegistered = 1;
    t_state = NULL;
    thread_state();
    atexit(p_shutdown);
}
