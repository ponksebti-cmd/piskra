#ifndef PISKRA_DYNAMIC_H
#define PISKRA_DYNAMIC_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Value tags and layouts are shared with the compiler so generated QBE IL can
   inline fast paths against the exact same offsets the runtime uses.

   MEMORY MODEL
   ------------
   Every heap object (value, environment, binding cell) is reference counted.
   Generated code never touches reference counts directly: exported runtime
   functions returning PValue* return an OWNED reference already registered on
   the calling thread's resource stack, and p_mark()/p_pop(mark) bracket
   statement and function scopes. Arguments are borrowed. Values stored into
   containers, environments or closures are retained by the callee.

   Reference cycles (list/map cycles, closure<->environment cycles) are
   reclaimed automatically by a deterministic mark/sweep cycle collector that
   runs at statement boundaries when no native task is executing, and
   unconditionally at shutdown. There are no weak references and no user-facing
   manual memory management. */
typedef enum {
    V_NIL, V_INT, V_FLOAT, V_BOOL, V_STRING, V_LIST, V_MAP, V_FUNCTION,
    V_REF, V_TASK, V_MODULE
} VTag;

typedef struct PValue PValue;
typedef struct PMeta PMeta; /* metatable hooks (defined in piskra_dynamic.c) */
typedef struct PEnv PEnv;
typedef struct PCell PCell;
typedef struct Entry Entry;
typedef struct PTask PTask;
typedef struct Shape Shape; /* hidden class for record-shaped maps (defined in piskra_dynamic.c) */
typedef struct PStringBuilder PStringBuilder;
typedef PValue *(*PFunction)(PEnv *, int64_t, PValue **);

/* Tagged small integers (SMI): a PValue* whose low bit is set encodes a signed
   integer in the remaining bits, so the common case of small integers needs no
   heap allocation at all. Out-of-range integers fall back to a heap V_INT box.
   Every retain/release/mark/ownership path must treat a tagged-int pointer as
   an opaque value (never dereference it). */
#define P_VALUE_TAG_INT 1u
#define P_TAGGED_INT_MIN (-(1LL << 61))
#define P_TAGGED_INT_MAX  ((1LL << 61) - 1)
static inline int p_value_is_tagged_int(const PValue *p) {
    return ((uintptr_t)(p) & (uintptr_t)P_VALUE_TAG_INT) != 0;
}
static inline PValue *p_value_make_tagged_int(long long n) {
    return (PValue *)(((intptr_t)n << 1) | (intptr_t)P_VALUE_TAG_INT);
}
static inline long long p_value_tagged_int_value(const PValue *p) {
    return (long long)((intptr_t)(p) >> 1);
}
/* Safe tag reader used throughout the runtime: a tagged small integer has no
   real PValue memory behind it, so reading `v->tag` would fault. Map it to
   V_INT instead; every switch's V_INT case then uses the tag-aware integer()/
   number() accessors. Never dereferences a tagged-int pointer. Defined in
   piskra_dynamic.c (where PValue is complete); declared here for all TUs. */
int p_value_tagof(PValue *v);
#define tagof(v) p_value_tagof(v)

/* A binding cell is one mutable variable slot. It is owned by an environment
   entry, a closure reference value, or the resource stack. */
struct PCell {
    int64_t rc;
    int64_t gcTrial;
    int gcTracked;
    int gcGone;
    int gcMark;
    PCell *gcPrev, *gcNext;
    PValue *value; /* owned */
    int initPending;     /* 1 until first p_cell_set: cyclic-import TDZ guard */
    char *initName;      /* owned; binding name for the TDZ error (initPending only) */
};

/* Map entry. `value` is at offset 8, which the compiler's inline cache reads
   directly. Both the key and the value are owned references. Entries are
   linked through `next` in insertion order (the iteration order) and
   simultaneously chained through `hashNext` in the map's bucket table. */
struct Entry {
    PValue *keyValue;
    PValue *value;
    Entry *next;
    Entry *hashNext;
    unsigned long long hash; /* cached value_hash(keyValue) */
};

struct PEnv {
    PEnv *parent; /* owned */
    void *first;  /* EnvEntry*, runtime-private */
    int64_t rc;
    int64_t gcTrial;
    int gcTracked;
    int gcGone;
    int gcMark;
    PEnv *gcPrev, *gcNext;
};

enum PListStorageKind { P_LIST_GENERIC = 0, P_LIST_INT = 1, P_LIST_BOOL = 2, P_LIST_FLOAT = 3 };

struct PValue {
    VTag tag;
    int64_t rc; /* < 0 => immortal singleton */
    int64_t gcTrial;
    int gcTracked;
    int gcGone;
    int gcMark;
    PValue *gcPrev, *gcNext;
    union {
        long long integer;
        double real;
        int boolean;
        struct { char *data; int64_t len; int64_t cap; unsigned long long strHash; int strHashReady; char small[24]; } string; /* mutable, NUL-terminated; short strings live in the existing union space, strHash caches map hashes */
        struct {
            PValue **items;
            long long *intItems;
            size_t len;
            size_t cap;
            int storageKind;
            int width;
        } list;
        struct {
            Entry *first;
            Entry *last;
            size_t len;
            PEnv *viewEnv;
            unsigned long long gen;
            Shape *shape;     /* hidden class for record-shaped maps; NULL = generic */
            Entry **slots;    /* shape->nkeys Entry* slots when shape != NULL; NULL otherwise */
            unsigned char sealed; /* 1 = shape is immutable (e.g. a literal / parsed record): no transition checks needed */
        } map;
        struct {
            PFunction call;
            PEnv *env;
            const char *referenceFlags;
            int64_t paramCount;
            int copyArgs;
            int kind; /* 0 = plain call, 1 = async (fiber task), 2 = thread (OS-thread task) */
            const char *signature; /* compiler-owned static type descriptor; NULL for builtins */
        } function;
        struct { PCell *cell; } reference;
        struct { PEnv *exports; } module; /* V_MODULE: wraps the exports env */
        PTask *task;
    } as;
    /* Tail fields (after the union, so no existing offset changes):
       `frozen` marks deep-frozen const values (any mutation attempt raises
       a Type error); `mapBuckets`/`mapBucketCount` are the V_MAP hash
       table (power-of-two bucket count, NULL when never inserted into). */
    int frozen;
    Entry **mapBuckets;
    size_t mapBucketCount;
    PMeta *meta; /* metatable hooks; only V_MAP values carry one (NULL = none) */
};

/* Set to 1 immediately before the first native task is created and never
   cleared. While it is 0 the process is single-threaded: locking and atomic
   reference counts are elided. */
extern volatile int p_locks_active;

void p_init(void);
void p_set_argv(int argc, char **argv); /* called by generated main() */
PValue *p_program_argv_list(void);       /* argv as a list of strings */
void p_shutdown(void);

/* ---------- temporary resource stack ---------- */
int64_t p_mark(void);
void p_pop(int64_t mark);
void p_push_value(PValue *value);
void p_push_env(PEnv *env);
PValue *p_retain(PValue *value);
void p_release(PValue *value);
PValue *p_own_borrowed(PValue *value); /* retain + register a borrowed value */
/* Retain `result`, release everything created since `mark`, register result
   and return it. Generated functions use this as their return path. */
PValue *p_exit(PValue *result, int64_t mark);

/* ---------- values (all exported constructors register heap results) ---------- */
PValue *p_nil(void);
PValue *p_int(long long n);
PValue *p_float(double n);
PValue *p_bool(int64_t b);
PValue *p_string(const char *s);
PValue *p_string_len(const char *s, int64_t len);
PValue *p_literal_string(const char *text);
PValue *p_list(void);
PValue *p_map(void);
/* Promote a fully-constructed, string-keyed map into a record-shaped map by
   attaching a hidden class (interning its key set) and a slot cache of
   Entry* pointers. No-op (and safe) for maps with a viewEnv, metatable
   hooks, non-string keys, or an already-attached shape. The Entry chain
   remains the source of truth, so all existing map operations keep working. */
void p_map_make_record(PValue *map);
/* Like p_map_make_record, but also marks the resulting record as sealed: its
   shape is known to be immutable, so the read paths can skip transition
   bookkeeping. Safe no-op if the map cannot be shaped. */
void p_map_make_record_sealed(PValue *map);
PValue *p_function(PFunction fn, PEnv *env, const char *referenceFlags, int64_t paramCount, int64_t copyArgs, int64_t kind);
PValue *p_copy_value(PValue *value); /* explicit deep copy (.copy()) */

PStringBuilder *p_string_builder_new(PValue *initial);
void p_string_builder_append_literal(PStringBuilder *builder, const char *text);
PValue *p_string_builder_value(PStringBuilder *builder);

/* ---------- binding cells ---------- */
PCell *p_cell_new(void);
PValue *p_cell_get(PCell *cell);
void p_cell_set(PCell *cell, PValue *value);
PValue *p_ref_cell(PCell *cell);
PValue *p_ref_value(PValue *value);
PValue *p_ref(PEnv *env, const char *name);

/* ---------- environments ---------- */
PEnv *p_env_new(PEnv *parent);
PEnv *p_env_root(PEnv *env); /* registered on the resource stack */
void p_env_reset_iteration(PEnv *env, const char *keepFirst, const char *keepSecond);
void p_env_bind_iter(PEnv *env, PValue *sequence, long long index, const char *first, const char *second, int64_t pair);
PValue *p_env_bind_iter_value(PEnv *env, PValue *sequence, long long index, const char *name); /* borrowed; the iteration cell owns it */
PValue *p_globals(PEnv *env);
PValue *p_env_get(PEnv *env, const char *name);
void p_env_set(PEnv *env, const char *name, PValue *value);
void p_env_set_static(PEnv *env, const char *name, PValue *value);
void p_env_define(PEnv *env, const char *name, PValue *value);
void p_env_define_static(PEnv *env, const char *name, PValue *value);
void p_env_define_param(PEnv *env, const char *name, PValue *value, int64_t byReference);
void p_env_define_param_static(PEnv *env, const char *name, PValue *value, int64_t byReference);
PCell *p_env_own_cell(PEnv *env, const char *name); /* retained; NULL when absent */
void p_env_define_cell(PEnv *env, const char *name, PCell *cell);
void p_env_add_assign_static(PEnv *env, const char *name, PValue *value);
void p_extend_receiver(PEnv *env, const char *name, PValue *value);
void p_install_builtins(PEnv *env);

/* ---------- calls, arguments, tasks ---------- */
PValue *p_call(PValue *fn, int64_t argc, PValue **argv);
PValue *p_spawn(PValue *fn, int64_t argc, PValue **argv, int64_t parallel);
PValue *p_await(PValue *task);
PValue *p_arg_raw(PValue **argv, int64_t index, int64_t argc); /* borrowed; may be V_REF */
PValue *p_deref(PValue *value);                          /* borrowed */
PValue **p_args_copy(PValue **argv, int64_t argc, int64_t count); /* registered malloc'd array */
PValue *p_call_top(PValue *fn, int64_t argc, PValue **argv);  /* guarded entry point */
void p_extension_register(const char *name, PValue *function);
PValue *p_extension_call(PValue *receiverRef, const char *name, int64_t argc, PValue **argv);

/* ---------- operators ---------- */
PValue *p_add(PValue *a, PValue *b);
PValue *p_sub(PValue *a, PValue *b);
PValue *p_mul(PValue *a, PValue *b);
PValue *p_div(PValue *a, PValue *b);
PValue *p_mod(PValue *a, PValue *b);
PValue *p_neg(PValue *a);
PValue *p_not(PValue *a);
PValue *p_logic_and(PValue *a, PValue *b);
PValue *p_logic_or(PValue *a, PValue *b);
PValue *p_bit_not(PValue *a);
PValue *p_bit_and(PValue *a, PValue *b);
PValue *p_bit_or(PValue *a, PValue *b);
PValue *p_bit_xor(PValue *a, PValue *b);
PValue *p_shift_left(PValue *a, PValue *b);
PValue *p_shift_right(PValue *a, PValue *b);
PValue *p_cmp(PValue *a, PValue *b, int64_t op);

/* ---------- metatables (value hooks on maps) ---------- */
/* Hook ids for p_meta_define; registered from Piskra with the matching
   `onX` registrar names (m.onAdd(fn)). A hook is a plain function taking
   the map itself as its first argument. Passing nil clears a hook. */
enum {
    P_META_INDEX = 0,    /* (self, key) -> value for a missing key */
    P_META_NEWINDEX,     /* (self, key, value) before a new key is stored */
    P_META_ASSIGN,       /* (self, key, value) after any store */
    P_META_DELETE,       /* (self, key) before an existing key is removed */
    P_META_STRING,       /* (self) -> string conversion */
    P_META_ADD,          /* (self, other) */
    P_META_SUBTRACT,     /* (self, other) */
    P_META_MULTIPLY,     /* (self, other) */
    P_META_DIVIDE,       /* (self, other) */
    P_META_MODULO,       /* (self, other) */
    P_META_EQUAL,        /* (self, other) -> bool, for == / != */
    P_META_COMPARE,      /* (self, other) -> bool meaning self < other */
    P_META_LENGTH,       /* (self) -> len() */
    P_META_ITERATE,      /* (self) -> iterable to loop over instead */
    P_META_CONTAINS,     /* (self, key) -> bool, for `key in self` */
    P_META_CALL,         /* (self, args...) when the map is called */
    P_META_COUNT
};
void p_meta_define(PValue *map, int64_t hook, PValue *fn); /* fn: function or nil */
int64_t p_meta_hook_id(const char *name); /* "onAdd" -> P_META_ADD, else -1 */
PValue *p_contains(PValue *item, PValue *container); /* `item in container` */
PValue *p_iter_resolve(PValue *value); /* effective iterable (onIterate) */
int64_t p_truthy(PValue *v);
long long p_as_int(PValue *v);
/* Tag-aware type predicates. A tagged small integer is ONLY an integer, so it
   is never float/string/bool/list/map/etc. Use these instead of raw tag
   comparisons wherever a value may carry a tagged integer. */
int64_t p_is_int(PValue *v);
int64_t p_is_float(PValue *v);
int64_t p_is_string(PValue *v);
int64_t p_is_bool(PValue *v);
int64_t p_is_list(PValue *v);
int64_t p_is_map(PValue *v);
int64_t p_is_nil(PValue *v);
int64_t p_is_function(PValue *v);
int64_t p_is_ref(PValue *v);
PValue *p_to_string(PValue *v);
PValue *p_concat(PValue *a, PValue *b);
void p_string_append_inplace(PValue *s, PValue *text); /* append in place (shared alias semantics) */
long long p_string_length(PValue *v); /* borrowed; 0 unless v is a string */
PValue *p_int_unchecked(long long n); /* same as p_int; no range check needed */

/* ---------- containers, strings, misc ---------- */
PValue *p_index(PValue *container, PValue *key);
PValue *p_index_int(PValue *container, long long key); /* p_index with a proven-native integer key */
long long p_index_int_truthy(PValue *container, long long key); /* truthiness of list[i] without boxing the element */
long long p_index_is_nil(PValue *container, PValue *key); /* 1 if container[key] is absent, without boxing the result */
PValue *p_index_string(PValue *container, const char *key);
PValue *p_map_get_string_unlocked(PValue *map, const char *key);
PValue *p_list_push_int(PValue *list, long long value);
PValue *p_list_pop(PValue *list);
void p_index_set(PValue *container, PValue *key, PValue *value);
void p_index_set_int(PValue *container, long long key, long long value); /* p_index_set with proven-native integer key/value */
void p_index_set_bool(PValue *container, long long key, long long value); /* same raw index, boolean value (0/1) */
void p_index_set_string(PValue *container, const char *key, PValue *value);
/* Fused `container[key] += delta` (or -= when subtract != 0) for constant
   string keys. When the container is a plain map whose existing entry is an
   integer held only by the map (rc == 1, single-threaded), the entry is
   updated in place; every other case falls back to the ordinary
   read-add-store sequence. Temps created by the fallback are registered on
   the resource stack like the generic code path. */
void p_index_add_string(PValue *container, const char *key, PValue *delta, int64_t subtract);
/* Fused `container[key] += len(value)` (or -= when subtract != 0) for
   constant string keys: like p_index_add_string, but the length is taken
   on a raw long long inside the runtime, so no boxed length temporary is
   created on the fast path. */
void p_index_add_string_len(PValue *container, const char *key, PValue *value, int64_t subtract);
/* Same as p_index_add_string but for a runtime PValue key (looked up with
   map_find_key instead of a compile-time C string). delta is a raw long long
   so the increment never boxes a temporary. */
void p_index_add(PValue *container, PValue *key, long long delta, int64_t subtract);
PValue *p_field(PValue *container, const char *key);
void p_field_set(PValue *container, const char *key, PValue *value);
void p_list_add(PValue *list, PValue *value);
PValue *p_method(PValue *receiver, const char *name, int64_t argc, PValue **argv);
long long p_count(PValue *value);
PValue *p_type_of(PValue *value);
PValue *p_type_of_int(long long value);
int p_type_matches(PValue *value, const char *name);
long long p_iter_count(PValue *value);
PValue *p_iter_key(PValue *value, long long index);
PValue *p_iter_value(PValue *value, long long index);
PValue *p_iter_unpack(PValue *value, long long index, long long targetIndex);
PValue *p_print_values(int64_t argc, PValue **argv);
PValue *p_nil_value(void);

void p_div_zero(void);
void p_mod_zero(void);

/* ---------- annotations ---------- */
void p_check_type(PValue *value, const char *descriptor);
void p_function_signature(PValue *value, const char *signature);

/* Deep-freeze a value: the value and every list/map/string reachable from
   it are marked immutable, and any later mutation attempt raises a Type
   error. Emitted for `const` bindings as a runtime safety net beneath the
   checker's static guarantees (globals() escapes, unanalyzable aliases). */
void p_freeze(PValue *value);

/* ---------- structured errors ---------- */
enum { P_TRY_NORMAL = 0, P_TRY_RETURN = 1, P_TRY_BREAK = 2, P_TRY_CONTINUE = 3, P_TRY_EXCEPTION = 4 };
enum { P_ERR_MATH = 0, P_ERR_TYPE = 1, P_ERR_INDEX = 2, P_ERR_MEMORY = 3, P_ERR_IO = 4, P_ERR_USER = 5 };

void p_flow_return(PValue *value);
void p_flow_break(void);
void p_flow_continue(void);
void p_flow_take(int64_t *status, PValue **value);

void p_raise(int64_t type, const char *message);
void p_raise_value(PValue *error);
void p_rethrow(PValue *error);
PValue *p_make_error(PValue *message, PValue *type);
/* tryFn/catchFn(optional)/finallyFn(optional) are function values. Results:
   outStatus receives P_TRY_*, outValue/outError receive registered owned
   values (outError only meaningful for P_TRY_EXCEPTION). */
void p_try_exec(PValue *tryFn, PValue *catchFn, PValue *finallyFn,
                int64_t *outStatus, PValue **outValue, PValue **outError);
PValue *p_warn_fn(int64_t argc, PValue **argv);
PValue *p_error_fn(int64_t argc, PValue **argv);
PValue *p_throw_fn(int64_t argc, PValue **argv);
PValue *p_error_types(void);
PValue *p_memory_stats(void);

/* ---------- modules ---------- */
/* The driver registers every module of the program (Piskra and native)
   before running the entry module. p_require runs a module's init function
   exactly once and returns its module value (wrapping the exports env);
   cycles observe the partially-initialized module. Exports are binding
   cells shared between the module env and the exports env, so named
   imports are live bindings. */
void p_module_register(const char *key, const char *display, PFunction initFn, const char *exportsCsv, int64_t isNative);
/* Shared-library module: loaded on first require (dlopen/LoadLibrary);
   `symbol` is the registration entry point inside it. */
void p_module_register_shared(const char *key, const char *display, const char *path, const char *symbol, const char *exportsCsv);
PValue *p_require(const char *key);
PValue *p_module_run(const char *key); /* entry point: guarded load, returns init result */
void p_module_bind(PValue *module, const char *origName, PEnv *env, const char *alias);
void p_module_reexport(PValue *module, const char *origName, PEnv *exportsEnv, const char *alias);
PEnv *p_module_exports_env(PEnv *moduleEnv); /* borrowed; registry-owned */

/* ---------- inline cache helpers for constant-key reads ----------
   The first three fields (map, entry, gen) match the inline-assembly fast
   path emitted by the codegen (it reads them at offsets 0/8/16). `shape`
   and `slot` extend the cache for the hidden-class fast path: when the map
   carries a Shape, a cached (shape, slot) pair reads the field directly
   across every record of that shape. */
typedef struct { PValue *map; Entry *entry; unsigned long long gen; Shape *shape; int64_t slot; } MapIC;
PValue *p_ic_index(PValue *obj, const char *key, MapIC *ic);
PValue *p_ic_field(PValue *obj, const char *key, MapIC *ic);
PValue *p_own_cached(PValue *value); /* register a borrowed cached value */

#ifdef __cplusplus
}
#endif

#endif
