#ifndef PISKRA_DYNAMIC_H
#define PISKRA_DYNAMIC_H
#include <stddef.h>

/* Value tags and layouts are shared with the compiler so generated QBE IL
   can inline fast paths (tag checks, unboxed list reads, map inline caches)
   against the exact same offsets the runtime uses. */
typedef enum { V_NIL, V_INT, V_FLOAT, V_BOOL, V_STRING, V_LIST, V_MAP, V_FUNCTION, V_REF, V_TASK } VTag;
typedef struct PValue PValue;
typedef struct Entry Entry;
typedef struct PEnv PEnv;
typedef struct PTask PTask;
typedef PValue *(*PFunction)(PEnv *, long, PValue **);

struct Entry { char *key; PValue *keyValue; PValue *value; PValue **alias; Entry *next; };
struct PEnv { PEnv *parent; Entry *first; };
struct PValue {
    VTag tag;
    union {
        long long integer;
        double real;
        int boolean;
        char *string;
        struct { PValue **items; long long *intItems; size_t len; size_t cap; int integerOnly; int width; unsigned rc; } list;
        struct { Entry *first; Entry *last; size_t len; PEnv *viewEnv; unsigned long long gen; } map;
        struct { PFunction call; PEnv *env; const char *referenceFlags; long paramCount; int copyArgs; } function;
        struct { PValue **slot; } reference;
        PTask *task;
    } as;
};

/* Monomorphic inline-cache slot for constant-key map reads. */
typedef struct { PValue *map; Entry *entry; unsigned long long gen; } MapIC;

/* Set to 1 immediately before the first native task is created and never
   cleared. While it is 0 the process is single-threaded and every runtime
   mutex can be skipped; only the main thread ever observes0, and the main
   thread serializes its own sections, so lock elision is safe. */
extern volatile int p_locks_active;

void p_init(void);
void p_shutdown(void);
PValue *p_nil(void);
PValue *p_int(long long n);
PValue *p_float(double n);
PValue *p_bool(long b);
PValue *p_string(const char *s);
typedef struct PStringBuilder PStringBuilder;
PStringBuilder *p_string_builder_new(PValue *initial);
void p_string_builder_append_literal(PStringBuilder *builder, const char *text);
PValue *p_string_builder_value(PStringBuilder *builder);
PValue *p_list(void);
PValue *p_map(void);
PValue *p_function(PFunction fn, PEnv *env, const char *referenceFlags, long paramCount, long copyArgs);
PEnv *p_env_new(PEnv *parent);
void p_env_reset_iteration(PEnv *env, const char *keepFirst, const char *keepSecond);
void p_env_bind_iter(PEnv *env, PValue *sequence, long long index, const char *first, const char *second, long pair);
PValue *p_ref(PEnv *env, const char *name);
PValue *p_ref_value(PValue *value);
PValue *p_ref_slot(PValue **slot);
void p_extension_register(const char *name, PValue *function);
PValue *p_extension_call(PValue *receiverRef, const char *name, long argc, PValue **argv);
void p_env_define_param(PEnv *env, const char *name, PValue *value, long byReference);
PValue *p_globals(PEnv *env);
PValue *p_env_get(PEnv *env, const char *name);
void p_env_set(PEnv *env, const char *name, PValue *value);
void p_env_define(PEnv *env, const char *name, PValue *value);
/* Static-key variants: `name` must outlive the env (e.g. a QBE data string). */
void p_env_set_static(PEnv *env, const char *name, PValue *value);
void p_env_define_static(PEnv *env, const char *name, PValue *value);
void p_env_define_param_static(PEnv *env, const char *name, PValue *value, long byReference);
void p_install_builtins(PEnv *env);
PValue *p_call(PValue *fn, long argc, PValue **argv);
PValue *p_spawn(PValue *fn, long argc, PValue **argv, long parallel);
PValue *p_await(PValue *task);
PValue *p_arg(PValue **argv, long index, long argc);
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
PValue *p_cmp(PValue *a, PValue *b, long op);
long p_truthy(PValue *v);
long long p_as_int(PValue *v);
long p_is_int(PValue *v);
PValue *p_to_string(PValue *v);
PValue *p_concat(PValue *a, PValue *b);
PValue *p_index(PValue *container, PValue *key);
PValue *p_index_string(PValue *container, const char *key);
PValue *p_map_get_string_unlocked(PValue *map, const char *key);
PValue *p_list_push_int(PValue *list, long long value);
PValue *p_list_pop(PValue *list);
void p_index_set(PValue *container, PValue *key, PValue *value);
PValue *p_field(PValue *container, const char *key);
void p_field_set(PValue *container, const char *key, PValue *value);
void p_list_add(PValue *list, PValue *value);
PValue *p_method(PValue *receiver, const char *name, long argc, PValue **argv);
long long p_count(PValue *value);
PValue *p_type_of(PValue *value); /* shared static singletons — no allocation */
PValue *p_type_of_int(long long value); /* type(native int) without boxing */
PValue *p_literal_string(const char *text); /* memoized string literals */
long long p_iter_count(PValue *value);
PValue *p_iter_key(PValue *value, long long index);
PValue *p_iter_value(PValue *value, long long index);
PValue *p_iter_unpack(PValue *value, long long index, long long targetIndex);
PValue *p_print_values(long argc, PValue **argv);
PValue *p_nil_value(void);

/* Constant-divisor division errors, matching p_div/p_mod messages. */
void p_div_zero(void);
void p_mod_zero(void);

/* Inline-cache helpers: return the value for a constant string key,
   recording the map/entry/generation in *ic for the compiler's inline
   fast path. Fallbacks preserve p_index_string / p_field semantics. */
PValue *p_ic_index(PValue *obj, const char *key, MapIC *ic);
PValue *p_ic_field(PValue *obj, const char *key, MapIC *ic);

#endif
