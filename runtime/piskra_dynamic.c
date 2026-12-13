#include "piskra_dynamic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <limits.h>
#include <pthread.h>

typedef struct AllocNode { void *ptr; struct AllocNode *prev; struct AllocNode *next; struct AllocNode *hashNext; } AllocNode;
typedef struct Extension Extension;
struct PStringBuilder { char *data; size_t len; size_t cap; };

/* Single-threaded fast path: the mutexes are only taken once a native task
   exists. p_locks_active is set before the first pthread_create and never
   cleared, so only the main thread can ever run with the flag still0, and
   the main thread serializes its own lock regions with its own spawns. */
volatile int p_locks_active = 0;
#define P_LOCK(m) do { if (p_locks_active) pthread_mutex_lock(&(m)); } while (0)
#define P_UNLOCK(m) do { if (p_locks_active) pthread_mutex_unlock(&(m)); } while (0)
struct Extension { char *name; PValue *function; Extension *next; };
struct PTask { pthread_t thread; pthread_mutex_t mutex; pthread_cond_t completed; int finished, joining, joined, parallel; PValue *result; PValue *function; PValue **args; long argc; PTask *next; };
static pthread_mutex_t allocMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t envMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t valueMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t printMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t taskMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t extensionMutex = PTHREAD_MUTEX_INITIALIZER;
static PTask *tasks;
static Extension *extensions;
static int shuttingDown;
static _Thread_local int insideTask;
static AllocNode *allocs;
static AllocNode **allocHash;
static size_t allocHashCap, allocCount;
static int initRegistered;
static PValue nilSingleton = { .tag = V_NIL };
#define SMALL_INT_MIN (-128)
#define SMALL_INT_MAX 383
static PValue smallIntCache[SMALL_INT_MAX - SMALL_INT_MIN + 1];
static pthread_once_t smallIntCacheOnce = PTHREAD_ONCE_INIT;
static void init_small_int_cache(void) {
    for (long long n = SMALL_INT_MIN; n <= SMALL_INT_MAX; ++n) {
        PValue *value = &smallIntCache[n - SMALL_INT_MIN];
        value->tag = V_INT;
        value->as.integer = n;
    }
}

static void out_of_memory(void) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
static size_t ptr_bucket(const void *ptr, size_t cap) { return ((uintptr_t)ptr >> 4) % cap; }
static void rehash_allocs(size_t cap) {
    AllocNode **buckets = (AllocNode **)calloc(cap, sizeof(AllocNode *));
    if (!buckets) out_of_memory();
    for (AllocNode *n = allocs; n; n = n->next) {
        size_t b = ptr_bucket(n->ptr, cap);
        n->hashNext = buckets[b]; buckets[b] = n;
    }
    free(allocHash); allocHash = buckets; allocHashCap = cap;
}
static AllocNode **find_alloc_link(const void *ptr) {
    if (!ptr || !allocHashCap) return NULL;
    AllocNode **link = &allocHash[ptr_bucket(ptr, allocHashCap)];
    while (*link && (*link)->ptr != ptr) link = &(*link)->hashNext;
    return link;
}
static void *p_alloc(size_t size) {
    P_LOCK(allocMutex);
    void *p = calloc(1, size ? size : 1);
    AllocNode *n = (AllocNode *)malloc(sizeof(AllocNode));
    if (!p || !n) { free(p); free(n); out_of_memory(); }
    if (!allocHashCap) rehash_allocs(1021);
    n->ptr = p; n->prev = NULL; n->next = allocs; if (allocs) allocs->prev = n; allocs = n;
    size_t b = ptr_bucket(p, allocHashCap); n->hashNext = allocHash[b]; allocHash[b] = n;
    allocCount++;
    if (allocCount > allocHashCap - allocHashCap / 4) rehash_allocs(allocHashCap * 2 + 1);
    P_UNLOCK(allocMutex);
    return p;
}
static void p_free(void *ptr) {
    if (!ptr) return;
    P_LOCK(allocMutex);
    AllocNode **link = find_alloc_link(ptr);
    if (!link || !*link) { P_UNLOCK(allocMutex); return; }
    AllocNode *n = *link; *link = n->hashNext;
    if (n->prev) n->prev->next = n->next; else allocs = n->next;
    if (n->next) n->next->prev = n->prev;
    free(n->ptr); free(n); allocCount--;
    if (allocHashCap > 1021 && allocCount < allocHashCap / 8) {
        size_t cap = allocHashCap / 2;
        if (cap < 1021) cap = 1021;
        rehash_allocs(cap);
    }
    P_UNLOCK(allocMutex);
}
static void join_task(PTask *task) {
    pthread_mutex_lock(&task->mutex);
    while (!task->finished || task->joining) pthread_cond_wait(&task->completed, &task->mutex);
    if (task->joined) { pthread_mutex_unlock(&task->mutex); return; }
    task->joining = 1;
    pthread_mutex_unlock(&task->mutex);
    pthread_join(task->thread, NULL);
    pthread_mutex_lock(&task->mutex);
    task->joined = 1; task->joining = 0;
    pthread_cond_broadcast(&task->completed);
    pthread_mutex_unlock(&task->mutex);
}
void p_shutdown(void) {
    if (insideTask) return;
    P_LOCK(taskMutex);
    shuttingDown = 1;
    PTask *task = tasks;
    P_UNLOCK(taskMutex);
    while (task) { PTask *next = task->next; join_task(task); pthread_cond_destroy(&task->completed); pthread_mutex_destroy(&task->mutex); free(task); task = next; }
    P_LOCK(taskMutex); tasks = NULL; shuttingDown = 0; P_UNLOCK(taskMutex);
    P_LOCK(extensionMutex); extensions = NULL; P_UNLOCK(extensionMutex);
    P_LOCK(allocMutex);
    AllocNode *n = allocs;
    while (n) { AllocNode *next = n->next; free(n->ptr); free(n); n = next; }
    allocs = NULL; allocCount = 0;
    free(allocHash); allocHash = NULL; allocHashCap = 0;
    P_UNLOCK(allocMutex);
    initRegistered = 0;
}
void p_init(void) { if (!initRegistered) { atexit(p_shutdown); initRegistered = 1; } }
static PValue *new_value(VTag tag) { PValue *v=(PValue *)p_alloc(sizeof(PValue)); v->tag=tag; return v; }
PValue *p_nil(void) { return &nilSingleton; }
PValue *p_int(long long n) {
    if (n >= SMALL_INT_MIN && n <= SMALL_INT_MAX) {
        pthread_once(&smallIntCacheOnce, init_small_int_cache);
        return &smallIntCache[n - SMALL_INT_MIN];
    }
    PValue *v=new_value(V_INT); v->as.integer=n; return v;
}
PValue *p_float(double n) { PValue *v=new_value(V_FLOAT); v->as.real=n; return v; }
PValue *p_bool(long b) { PValue *v=new_value(V_BOOL); v->as.boolean=!!b; return v; }
PValue *p_string(const char *s) { PValue *v=new_value(V_STRING); size_t n=strlen(s); v->as.string=(char *)p_alloc(n+1); memcpy(v->as.string,s,n+1); return v; }
/* String literals are immutable and their addresses are stable (QBE data
   symbols), so memoize them: evaluating a literal in a loop no longer
   mallocs a fresh PValue every iteration. Evicted entries are re-created. */
PValue *p_literal_string(const char *s) {
    if (!s) s = "";
    enum { LIT_CACHE = 64 };
    static struct { const char *key; PValue *val; } cache[LIT_CACHE];
    static size_t next = 0;
    P_LOCK(valueMutex);
    for (size_t i = 0; i < LIT_CACHE; i++)
        if (cache[i].key == s && cache[i].val) {
            PValue *v = cache[i].val;
            P_UNLOCK(valueMutex);
            return v;
        }
    PValue *v = p_string(s);
    cache[next % LIT_CACHE].val = v;
    cache[next % LIT_CACHE].key = s;
    next++;
    P_UNLOCK(valueMutex);
    return v;
}
PStringBuilder *p_string_builder_new(PValue *initial) {
    PValue *text = !initial ? NULL : (initial->tag == V_STRING ? initial : p_to_string(initial));
    const char *source = text && text->tag == V_STRING ? text->as.string : "";
    size_t len = strlen(source), cap = len + 1;
    if (cap < 16) cap = 16;
    PStringBuilder *builder = (PStringBuilder *)p_alloc(sizeof(PStringBuilder));
    builder->data = (char *)p_alloc(cap); memcpy(builder->data, source, len + 1);
    builder->len = len; builder->cap = cap; return builder;
}
void p_string_builder_append_literal(PStringBuilder *builder, const char *text) {
    if (!builder || !text) return;
    size_t add = strlen(text);
    if (add > SIZE_MAX - builder->len - 1) out_of_memory();
    size_t needed = builder->len + add + 1;
    if (needed > builder->cap) {
        size_t cap = builder->cap ? builder->cap : 16;
        while (cap < needed) { if (cap > SIZE_MAX / 2) { cap = needed; break; } cap *= 2; }
        char *data = (char *)p_alloc(cap); memcpy(data, builder->data, builder->len + 1);
        p_free(builder->data); builder->data = data; builder->cap = cap;
    }
    memcpy(builder->data + builder->len, text, add + 1); builder->len += add;
}
PValue *p_string_builder_value(PStringBuilder *builder) { return p_string(builder ? builder->data : ""); }
PValue *p_list(void) { PValue *list=new_value(V_LIST); list->as.list.integerOnly=1; list->as.list.rc=1; return list; }
PValue *p_map(void) { return new_value(V_MAP); }
PValue *p_function(PFunction fn, PEnv *env, const char *referenceFlags, long paramCount, long copyArgs) { PValue *v=new_value(V_FUNCTION); v->as.function.call=fn; v->as.function.env=env; v->as.function.referenceFlags=referenceFlags; v->as.function.paramCount=paramCount; v->as.function.copyArgs=!!copyArgs; return v; }
PEnv *p_env_new(PEnv *parent) { PEnv *e=(PEnv *)p_alloc(sizeof(PEnv)); e->parent=parent; return e; }
void p_env_reset_iteration(PEnv *env, const char *keepFirst, const char *keepSecond) {
    if (!env) return;
    P_LOCK(envMutex);
    Entry **link = &env->first;
    while (*link) {
        Entry *item = *link;
        if ((keepFirst && !strcmp(item->key, keepFirst)) || (keepSecond && !strcmp(item->key, keepSecond))) {
            link = &item->next;
            continue;
        }
        *link = item->next;
        p_free(item->key);
        p_free(item);
    }
    P_UNLOCK(envMutex);
}
static Entry *entry_find(Entry *e, const char *key) { for (;e;e=e->next) if (e->key==key||(key&&!strcmp(e->key,key))) return e; return NULL; }
static char *copy_cstr(const char *s);
static char *copy_cstr(const char *s) { size_t n=strlen(s); char *r=(char *)p_alloc(n+1); memcpy(r,s,n+1); return r; }
void p_env_define(PEnv *env,const char *name,PValue *value) {
    if (!env) return;
    P_LOCK(envMutex);
    Entry *e=entry_find(env->first,name);
    if (e) { if (e->alias) *e->alias=value?value:p_nil(); else e->value=value; P_UNLOCK(envMutex); return; }
    e=(Entry *)p_alloc(sizeof(Entry)); e->key=copy_cstr(name); e->value=value?value:p_nil(); e->next=env->first; env->first=e;
    P_UNLOCK(envMutex);
}
PValue *p_env_get(PEnv *env,const char *name) {
    P_LOCK(envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { PValue *value=item->alias?*item->alias:item->value; P_UNLOCK(envMutex); return value; } }
    P_UNLOCK(envMutex); return p_nil();
}
void p_env_define_static(PEnv *env,const char *name,PValue *value) {
    if (!env) return;
    P_LOCK(envMutex);
    Entry *e=entry_find(env->first,name);
    if (e) { if (e->alias) *e->alias=value?value:p_nil(); else e->value=value; P_UNLOCK(envMutex); return; }
    e=(Entry *)p_alloc(sizeof(Entry)); e->key=(char *)name; e->value=value?value:p_nil(); e->next=env->first; env->first=e;
    P_UNLOCK(envMutex);
}
void p_env_set_static(PEnv *env,const char *name,PValue *value) {
    P_LOCK(envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { if(item->alias)*item->alias=value?value:p_nil();else item->value=value?value:p_nil(); P_UNLOCK(envMutex); return; } }
    if(env){Entry *item=(Entry *)p_alloc(sizeof(Entry));item->key=(char *)name;item->value=value?value:p_nil();item->next=env->first;env->first=item;}
    P_UNLOCK(envMutex);
}
void p_env_set(PEnv *env,const char *name,PValue *value) {
    P_LOCK(envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { if(item->alias)*item->alias=value?value:p_nil();else item->value=value?value:p_nil(); P_UNLOCK(envMutex); return; } }
    if(env){Entry *item=(Entry *)p_alloc(sizeof(Entry));item->key=copy_cstr(name);item->value=value?value:p_nil();item->next=env->first;env->first=item;}
    P_UNLOCK(envMutex);
}
static PValue **env_slot(PEnv *env,const char *name) {
    P_LOCK(envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { PValue **slot=item->alias?item->alias:&item->value; P_UNLOCK(envMutex); return slot; } }
    P_UNLOCK(envMutex); return NULL;
}
PValue *p_ref(PEnv *env,const char *name) {
    PValue **slot=env_slot(env,name);
    if(!slot)return p_ref_value(p_nil());
    PValue *ref=new_value(V_REF);ref->as.reference.slot=slot;return ref;
}
PValue *p_ref_value(PValue *value) { PValue **slot=(PValue **)p_alloc(sizeof(PValue *));*slot=value?value:p_nil();PValue *ref=new_value(V_REF);ref->as.reference.slot=slot;return ref; }
PValue *p_ref_slot(PValue **slot) { PValue *ref=new_value(V_REF);ref->as.reference.slot=slot;return ref; }
void p_extension_register(const char *name,PValue *function) {
    P_LOCK(extensionMutex);
    for(Extension *e=extensions;e;e=e->next)if(!strcmp(e->name,name)){e->function=function;P_UNLOCK(extensionMutex);return;}
    Extension *e=(Extension *)p_alloc(sizeof(Extension));e->name=copy_cstr(name);e->function=function;e->next=extensions;extensions=e;
    P_UNLOCK(extensionMutex);
}
PValue *p_extension_call(PValue *receiverRef,const char *name,long argc,PValue **argv) {
    P_LOCK(extensionMutex);PValue *function=NULL;for(Extension *e=extensions;e;e=e->next)if(!strcmp(e->name,name)){function=e->function;break;}P_UNLOCK(extensionMutex);
    if(!function){fprintf(stderr,"piskra: unknown extension method '%s'\n",name);exit(1);}
    if(!receiverRef||receiverRef->tag!=V_REF){fprintf(stderr,"piskra: extension receiver must be a value\n");exit(1);}
    PValue **slot=receiverRef->as.reference.slot;PValue **args=(PValue **)calloc((size_t)(argc+1),sizeof(PValue *));if(!args)out_of_memory();args[0]=receiverRef;for(long i=0;i<argc;i++)args[i+1]=argv[i];PValue *result=p_call(function,argc+1,args);free(args);return !result||result->tag==V_NIL?*slot:result;
}
void p_env_define_param(PEnv *env,const char *name,PValue *value,long byReference) {
    if(!byReference){p_env_define(env,name,value);return;}
    if(!value||value->tag!=V_REF){fprintf(stderr,"piskra: reference parameter '%s' requires a reference value\n",name);exit(1);}
    P_LOCK(envMutex);
    Entry *e=(Entry *)p_alloc(sizeof(Entry));e->key=copy_cstr(name);e->value=p_nil();e->alias=value->as.reference.slot;e->next=env->first;env->first=e;
    P_UNLOCK(envMutex);
}
void p_env_define_param_static(PEnv *env,const char *name,PValue *value,long byReference) {
    if(!byReference){p_env_define_static(env,name,value);return;}
    if(!value||value->tag!=V_REF){fprintf(stderr,"piskra: reference parameter '%s' requires a reference value\n",name);exit(1);}
    P_LOCK(envMutex);
    Entry *e=(Entry *)p_alloc(sizeof(Entry));e->key=(char *)name;e->value=p_nil();e->alias=value->as.reference.slot;e->next=env->first;env->first=e;
    P_UNLOCK(envMutex);
}
PValue *p_globals(PEnv *env) { PValue *v=p_map();v->as.map.viewEnv=env;return v; }
static double number(PValue *v) { if(!v)return 0; if(v->tag==V_FLOAT)return v->as.real; if(v->tag==V_INT)return (double)v->as.integer; if(v->tag==V_BOOL)return v->as.boolean; if(v->tag==V_STRING)return strtod(v->as.string,NULL); return 0; }
static long long integer(PValue *v) { return (long long)number(v); }
long long p_as_int(PValue *v) { return integer(v); }
long p_is_int(PValue *v) { return v && v->tag == V_INT; }
long p_truthy(PValue *v) {
    if(!v||v->tag==V_NIL)return 0;
    switch(v->tag){case V_BOOL:return v->as.boolean;case V_INT:return v->as.integer!=0;case V_FLOAT:return v->as.real!=0.0;case V_STRING:return v->as.string[0]!=0;default:return 1;}
}
PValue *p_to_string(PValue *v) {
    if(!v||v->tag==V_NIL)return p_string("nil");
    char buf[128];
    switch(v->tag){case V_STRING:return v;case V_INT:snprintf(buf,sizeof buf,"%lld",v->as.integer);return p_string(buf);case V_FLOAT:snprintf(buf,sizeof buf,"%.15g",v->as.real);return p_string(buf);case V_BOOL:return p_string(v->as.boolean?"true":"false");case V_LIST:return p_string("<list>");case V_MAP:return p_string("<map>");case V_FUNCTION:return p_string("<function>");case V_TASK:return p_string("<task>");default:return p_string("nil");}
}
static void discard_string_conversion(PValue *original,PValue *converted) { if(converted&&converted!=original){p_free(converted->as.string);p_free(converted);} }
PValue *p_concat(PValue *a,PValue *b) { PValue *sa=p_to_string(a),*sb=p_to_string(b);const char *x=sa->as.string,*y=sb->as.string;size_t nx=strlen(x),ny=strlen(y);if(nx>SIZE_MAX-ny-1)out_of_memory();char *buf=(char *)p_alloc(nx+ny+1);memcpy(buf,x,nx);memcpy(buf+nx,y,ny+1);PValue *result=p_string(buf);p_free(buf);discard_string_conversion(a,sa);discard_string_conversion(b,sb);return result; }
PValue *p_add(PValue *a,PValue *b) { if((a&&a->tag==V_STRING)||(b&&b->tag==V_STRING))return p_concat(a,b); if((a&&a->tag==V_FLOAT)||(b&&b->tag==V_FLOAT))return p_float(number(a)+number(b));return p_int(integer(a)+integer(b)); }
PValue *p_sub(PValue *a,PValue *b) { if((a&&a->tag==V_FLOAT)||(b&&b->tag==V_FLOAT))return p_float(number(a)-number(b));return p_int(integer(a)-integer(b)); }
PValue *p_mul(PValue *a,PValue *b) { if((a&&a->tag==V_FLOAT)||(b&&b->tag==V_FLOAT))return p_float(number(a)*number(b));return p_int(integer(a)*integer(b)); }
PValue *p_div(PValue *a,PValue *b) { double d=number(b);if(d==0){fprintf(stderr,"piskra: division by zero\n");exit(1);} if(a&&b&&a->tag==V_INT&&b->tag==V_INT)return p_int(a->as.integer/b->as.integer);return p_float(number(a)/d); }
PValue *p_mod(PValue *a,PValue *b) { long long d=integer(b);if(!d){fprintf(stderr,"piskra: modulo by zero\n");exit(1);}return p_int(integer(a)%d); }
PValue *p_neg(PValue *a) { if(a&&a->tag==V_FLOAT)return p_float(-a->as.real);return p_int(-integer(a)); }
PValue *p_not(PValue *a) { return p_bool(!p_truthy(a)); }
PValue *p_logic_and(PValue *a,PValue *b) { return p_bool(p_truthy(a) && p_truthy(b)); }
PValue *p_logic_or(PValue *a,PValue *b) { return p_bool(p_truthy(a) || p_truthy(b)); }
PValue *p_bit_not(PValue *a) { return p_int(~integer(a)); }
PValue *p_bit_and(PValue *a,PValue *b) { return p_int(integer(a) & integer(b)); }
PValue *p_bit_or(PValue *a,PValue *b) { return p_int(integer(a) | integer(b)); }
PValue *p_bit_xor(PValue *a,PValue *b) { return p_int(integer(a) ^ integer(b)); }
PValue *p_shift_left(PValue *a,PValue *b) { unsigned n=(unsigned)integer(b)&63u; return p_int((long long)((unsigned long long)integer(a)<<n)); }
PValue *p_shift_right(PValue *a,PValue *b) { unsigned n=(unsigned)integer(b)&63u; return p_int(integer(a)>>n); }

static int equal(PValue *a,PValue *b) {
    if(!a)a=p_nil();
    if(!b)b=p_nil();
    if(a==b)return 1;
    if((a->tag==V_INT||a->tag==V_FLOAT)&&(b->tag==V_INT||b->tag==V_FLOAT))return number(a)==number(b);
    if(a->tag!=b->tag)return 0;
    if(a->tag==V_STRING)return !strcmp(a->as.string,b->as.string);
    if(a->tag==V_BOOL)return a->as.boolean==b->as.boolean;
    return 0;
}
PValue *p_cmp(PValue *a,PValue *b,long op) {
    int c=0; if((a&&a->tag==V_STRING)&&(b&&b->tag==V_STRING))c=strcmp(a->as.string,b->as.string);else {double x=number(a),y=number(b);c=x<y?-1:x>y?1:0;}
    int eq=equal(a,b),r=0;switch(op){case 0:r=eq;break;case 1:r=!eq;break;case 2:r=c<0;break;case 3:r=c<=0;break;case 4:r=c>0;break;case 5:r=c>=0;break;}return p_bool(r);
}
static Entry *map_find(PValue *m,const char *key){for(Entry *e=m->as.map.first;e;e=e->next)if(e->keyValue&&e->keyValue->tag==V_STRING&&!strcmp(e->keyValue->as.string,key))return e;return NULL;}
static Entry *map_find_value(PValue *m,PValue *key){for(Entry *e=m->as.map.first;e;e=e->next)if(e->keyValue&&equal(e->keyValue,key))return e;return NULL;}
static void map_set_value(PValue *m,PValue *key,PValue *value){if(!key||key->tag==V_NIL){fprintf(stderr,"piskra: nil cannot be a map key\n");exit(1);}P_LOCK(valueMutex);if(m->as.map.viewEnv){if(key->tag!=V_STRING){P_UNLOCK(valueMutex);fprintf(stderr,"piskra: globals keys must be strings\n");exit(1);}p_env_set(m->as.map.viewEnv,key->as.string,value);P_UNLOCK(valueMutex);return;}Entry *e=map_find_value(m,key);if(e){e->value=value?value:p_nil();P_UNLOCK(valueMutex);return;}e=(Entry *)p_alloc(sizeof(Entry));e->keyValue=key;PValue *keyString=p_to_string(key);e->key=copy_cstr(keyString->as.string);discard_string_conversion(key,keyString);e->value=value?value:p_nil();e->next=NULL;if(m->as.map.last)m->as.map.last->next=e;else m->as.map.first=e;m->as.map.last=e;m->as.map.len++;P_UNLOCK(valueMutex);}
static void map_set(PValue *m,const char *key,PValue *value){map_set_value(m,p_string(key),value);}
/* Packed integer lists: `width` is the byte size of each element (1/2/4/8).
   width==0 means fresh (no elements yet) — the first push picks the narrowest
   width that fits the value, and a later out-of-range value widens the array
   in place. Boxed lists (integerOnly==0) never use width. The external list
   semantics are identical for every width; only memory footprint changes. */
static int int_width_for(long long v) {
    if (v >= -128 && v <= 127) return 1;
    if (v >= -32768 && v <= 32767) return 2;
    if (v >= INT32_MIN && v <= INT32_MAX) return 4;
    return 8;
}
static long long load_int_raw(const void *arr, size_t idx, int width) {
    switch (width) {
        case 1: return ((const int8_t *)arr)[idx];
        case 2: return ((const int16_t *)arr)[idx];
        case 4: return ((const int32_t *)arr)[idx];
        default: return ((const int64_t *)arr)[idx];
    }
}
static void store_int_raw(void *arr, size_t idx, int width, long long v) {
    switch (width) {
        case 1: ((int8_t *)arr)[idx] = (int8_t)v; break;
        case 2: ((int16_t *)arr)[idx] = (int16_t)v; break;
        case 4: ((int32_t *)arr)[idx] = (int32_t)v; break;
        default: ((int64_t *)arr)[idx] = (int64_t)v; break;
    }
}
/* Copy-on-write: when a list's storage is shared with a clone (rc > 1), the
   first mutation takes a private copy. rc is advisory — it is never
   decremented when a partner stops sharing (PValues are not individually
   freed), so it can overcount; overcount only costs a redundant copy and can
   never make two owners share storage they both believe is private. */
static void list_unshare_unlocked(PValue *list) {
    if (list->as.list.rc <= 1) return;
    list->as.list.rc = 1;
    size_t n = list->as.list.len, cap = list->as.list.cap;
    /* The old array stays alive: the sharing partner may still reference it.
       It is registered with the allocator, so p_shutdown reclaims it. */
    if (list->as.list.integerOnly) {
        if (cap && list->as.list.intItems) {
            int w = list->as.list.width ? list->as.list.width : 8;
            void *na = p_alloc(cap * (size_t)w);
            if (n) memcpy(na, list->as.list.intItems, n * (size_t)w);
            list->as.list.intItems = na;
        }
    } else {
        if (cap && list->as.list.items) {
            PValue **na = (PValue **)p_alloc(cap * sizeof(PValue *));
            if (n) memcpy(na, list->as.list.items, n * sizeof(PValue *));
            list->as.list.items = na;
        }
    }
}
/* Grow the element width so `v` fits (allocates the array on first use). */
static void list_ensure_width_unlocked(PValue *list, long long v) {
    list_unshare_unlocked(list);
    int want = int_width_for(v);
    int have = list->as.list.width;
    if (have == 0) { list->as.list.width = want; return; }
    if (want <= have) return;
    if (!list->as.list.cap) { list->as.list.width = want; return; }
    void *na = p_alloc(list->as.list.cap * (size_t)want);
    for (size_t i = 0; i < list->as.list.len; ++i)
        store_int_raw(na, i, want, load_int_raw(list->as.list.intItems, i, have));
    p_free(list->as.list.intItems);
    list->as.list.intItems = na;
    list->as.list.width = want;
}
static void list_promote_unlocked(PValue *list) {
    list_unshare_unlocked(list);
    if (!list->as.list.integerOnly) return;
    PValue **items = list->as.list.cap ? (PValue **)p_alloc(list->as.list.cap * sizeof(PValue *)) : NULL;
    for (size_t i = 0; i < list->as.list.len; ++i) items[i] = p_int(load_int_raw(list->as.list.intItems, i, list->as.list.width));
    p_free(list->as.list.intItems);
    list->as.list.intItems = NULL;
    list->as.list.items = items;
    list->as.list.integerOnly = 0;
    list->as.list.width = 0;
}
static void list_reserve_ints_unlocked(PValue *list) {
    if (list->as.list.len < list->as.list.cap) return;
    if (list->as.list.cap > SIZE_MAX / 2 / 8) out_of_memory();
    size_t cap = list->as.list.cap ? list->as.list.cap * 2 : 4;
    int w = list->as.list.width;
    if (!w) { w = 8; list->as.list.width = 8; }
    long long *items = (long long *)p_alloc(cap * (size_t)w);
    if (list->as.list.len) memcpy(items, list->as.list.intItems, list->as.list.len * (size_t)w);
    p_free(list->as.list.intItems);
    list->as.list.intItems = items;
    list->as.list.cap = cap;
}
static void list_reserve_values_unlocked(PValue *list) {
    if (list->as.list.len < list->as.list.cap) return;
    if (list->as.list.cap > SIZE_MAX / 2 / sizeof(PValue *)) out_of_memory();
    size_t cap = list->as.list.cap ? list->as.list.cap * 2 : 4;
    PValue **items = (PValue **)p_alloc(cap * sizeof(PValue *));
    if (list->as.list.len) memcpy(items, list->as.list.items, list->as.list.len * sizeof(PValue *));
    p_free(list->as.list.items);
    list->as.list.items = items;
    list->as.list.cap = cap;
}
static void list_add_unlocked(PValue *list, PValue *value) {
    list_unshare_unlocked(list);
    value = value ? value : p_nil();
    if (list->as.list.integerOnly && value->tag == V_INT) {
        list_ensure_width_unlocked(list, value->as.integer);
        list_reserve_ints_unlocked(list);
        store_int_raw(list->as.list.intItems, list->as.list.len, list->as.list.width, value->as.integer);
        list->as.list.len++;
        return;
    }
    list_promote_unlocked(list);
    list_reserve_values_unlocked(list);
    list->as.list.items[list->as.list.len++] = value;
}
void p_list_add(PValue *list,PValue *value){if(!list||list->tag!=V_LIST){fprintf(stderr,"piskra: add expects a list\n");exit(1);}P_LOCK(valueMutex);list_add_unlocked(list,value);P_UNLOCK(valueMutex);}
PValue *p_list_push_int(PValue *list, long long value) {
    if (!list || list->tag != V_LIST) { fprintf(stderr, "piskra: add expects a list\n"); exit(1); }
    P_LOCK(valueMutex);
    list_unshare_unlocked(list);
    if (list->as.list.integerOnly) {
        list_ensure_width_unlocked(list, value);
        list_reserve_ints_unlocked(list);
        store_int_raw(list->as.list.intItems, list->as.list.len, list->as.list.width, value);
        list->as.list.len++;
    } else {
        list_reserve_values_unlocked(list);
        list->as.list.items[list->as.list.len++] = p_int(value);
    }
    P_UNLOCK(valueMutex);
    return p_nil();
}
static PValue *list_at(PValue *l,long long i){
    if(!l||l->tag!=V_LIST)return p_nil();
    P_LOCK(valueMutex);
    if(i<1||(size_t)i>l->as.list.len){P_UNLOCK(valueMutex);return p_nil();}
    if(l->as.list.integerOnly){long long value=load_int_raw(l->as.list.intItems,i-1,l->as.list.width);P_UNLOCK(valueMutex);return p_int(value);}
    PValue *value=l->as.list.items[i-1];P_UNLOCK(valueMutex);return value;
}
PValue *p_index(PValue *c,PValue *key){if(!c)return p_nil();if(c->tag==V_LIST)return list_at(c,integer(key));if(c->tag==V_MAP){if(c->as.map.viewEnv)return key&&key->tag==V_STRING?p_env_get(c->as.map.viewEnv,key->as.string):p_nil();P_LOCK(valueMutex);Entry *e=map_find_value(c,key);PValue *value=e?e->value:p_nil();P_UNLOCK(valueMutex);return value;}if(c->tag==V_STRING){long long i=integer(key);size_t n=strlen(c->as.string);if(i<1||(size_t)i>n)return p_nil();char b[2]={c->as.string[i-1],0};return p_string(b);}return p_nil();}
PValue *p_index_string(PValue *c,const char *key){
    if(!c)return p_nil();
    if(c->tag==V_MAP){
        if(c->as.map.viewEnv)return p_env_get(c->as.map.viewEnv,key);
        P_LOCK(valueMutex);Entry *e=map_find(c,key);PValue *value=e?e->value:p_nil();P_UNLOCK(valueMutex);return value;
    }
    if(c->tag==V_LIST){long long i=(long long)strtod(key,NULL);return list_at(c,i);}
    if(c->tag==V_STRING){long long i=(long long)strtod(key,NULL);size_t n=strlen(c->as.string);if(i<1||(size_t)i>n)return p_nil();char b[2]={c->as.string[i-1],0};return p_string(b);}
    return p_nil();
}
PValue *p_map_get_string_unlocked(PValue *map, const char *key) {
    if (!map || map->tag != V_MAP) return p_nil();
    if (map->as.map.viewEnv) return p_env_get(map->as.map.viewEnv, key);
    Entry *entry = map_find(map, key);
    return entry ? entry->value : p_nil();
}
void p_index_set(PValue *c,PValue *key,PValue *value){
    if(!c)return;
    if(c->tag==V_MAP){map_set_value(c,key,value);return;}
    if(c->tag==V_LIST){
        long long i=integer(key);value=value?value:p_nil();P_LOCK(valueMutex);
        list_unshare_unlocked(c);
        if(i==(long long)c->as.list.len+1){list_add_unlocked(c,value);P_UNLOCK(valueMutex);return;}
        if(i<1||(size_t)i>c->as.list.len){P_UNLOCK(valueMutex);fprintf(stderr,"piskra: list index out of range\n");exit(1);}
        if(c->as.list.integerOnly&&value->tag==V_INT){
            list_ensure_width_unlocked(c, value->as.integer);
            store_int_raw(c->as.list.intItems, i-1, c->as.list.width, value->as.integer);
        }
        else{list_promote_unlocked(c);c->as.list.items[i-1]=value;}
        P_UNLOCK(valueMutex);return;
    }
    fprintf(stderr,"piskra: indexed assignment expects list or map\n");exit(1);
}
PValue *p_field(PValue *c,const char *key){if(!c)return p_nil();if(!strcmp(key,"count")&&(c->tag==V_LIST||c->tag==V_MAP))return p_int((long long)p_count(c));if(c->tag==V_MAP){if(c->as.map.viewEnv)return p_env_get(c->as.map.viewEnv,key);P_LOCK(valueMutex);Entry *e=map_find(c,key);PValue *value=e?e->value:p_nil();P_UNLOCK(valueMutex);return value;}return p_nil();}
void p_field_set(PValue *c,const char *key,PValue *v){if(!c||c->tag!=V_MAP){fprintf(stderr,"piskra: field assignment expects a map\n");exit(1);}if(c->as.map.viewEnv){p_env_set(c->as.map.viewEnv,key,v);return;}map_set(c,key,v);}
static void list_remove_at_unlocked(PValue *l,long long index){
    if(index<1||(size_t)index>l->as.list.len)return;
    list_unshare_unlocked(l);
    size_t at=(size_t)index-1,n=l->as.list.len-1;
    if(l->as.list.integerOnly){
        int w=l->as.list.width;
        if(w&&at<n)memmove((char *)l->as.list.intItems+(size_t)at*w,(const char *)l->as.list.intItems+(size_t)(at+1)*w,(size_t)(n-at)*w);
        l->as.list.len=n;
        if(n==0){p_free(l->as.list.intItems);l->as.list.intItems=NULL;l->as.list.cap=0;l->as.list.width=0;}
        else if(l->as.list.cap>8&&n<=l->as.list.cap/4){size_t cap=l->as.list.cap/2;if(cap<n)cap=n;long long *items=(long long *)p_alloc(cap*(size_t)w);memcpy(items,l->as.list.intItems,n*(size_t)w);p_free(l->as.list.intItems);l->as.list.intItems=items;l->as.list.cap=cap;}
        return;
    }
    for(size_t i=at;i<n;i++)l->as.list.items[i]=l->as.list.items[i+1];
    l->as.list.items[n]=NULL;l->as.list.len=n;
    if(n==0){p_free(l->as.list.items);l->as.list.items=NULL;l->as.list.cap=0;}
    else if(l->as.list.cap>8&&n<=l->as.list.cap/4){size_t cap=l->as.list.cap/2;if(cap<n)cap=n;PValue **items=(PValue **)p_alloc(cap*sizeof(PValue *));memcpy(items,l->as.list.items,n*sizeof(PValue *));p_free(l->as.list.items);l->as.list.items=items;l->as.list.cap=cap;}
}
static void list_remove_at(PValue *l,long long index){P_LOCK(valueMutex);list_remove_at_unlocked(l,index);P_UNLOCK(valueMutex);}
static void map_remove(PValue *m,PValue *key){P_LOCK(valueMutex);Entry **p=&m->as.map.first;Entry *prev=NULL;while(*p){Entry *e=*p;if(e->keyValue&&equal(e->keyValue,key)){*p=e->next;if(m->as.map.last==e)m->as.map.last=prev;m->as.map.len--;m->as.map.gen++;p_free(e->key);p_free(e);P_UNLOCK(valueMutex);return;}prev=e;p=&e->next;}P_UNLOCK(valueMutex);}
PValue *p_method(PValue *r,const char *name,long argc,PValue **argv){
    if(!r){fprintf(stderr,"piskra: method on nil\n");exit(1);}
    if(r->tag==V_LIST){
        if(!strcmp(name,"add")||!strcmp(name,"append")){if(argc)p_list_add(r,argv[0]);return r;}
        if(!strcmp(name,"insert")){if(argc<2)return r;P_LOCK(valueMutex);long long i=integer(argv[0]);if(i<1)i=1;if((size_t)i>r->as.list.len+1)i=(long long)r->as.list.len+1;list_add_unlocked(r,NULL);size_t at=(size_t)i-1;for(size_t j=r->as.list.len-1;j>at;j--)r->as.list.items[j]=r->as.list.items[j-1];r->as.list.items[at]=argv[1]?argv[1]:p_nil();P_UNLOCK(valueMutex);return r;}
        if(!strcmp(name,"removeAt")){if(argc)list_remove_at(r,integer(argv[0]));return r;}
        if(!strcmp(name,"remove")){if(argc){P_LOCK(valueMutex);for(size_t i=0;i<r->as.list.len;i++){int match;if(r->as.list.integerOnly){PValue *arg=argv[0];match=arg&&(arg->tag==V_INT||arg->tag==V_FLOAT)&&((double)load_int_raw(r->as.list.intItems,i,r->as.list.width)==number(arg));}else match=equal(r->as.list.items[i],argv[0]);if(match){list_remove_at_unlocked(r,(long long)i+1);break;}}P_UNLOCK(valueMutex);}return r;}
    }
    if(r->tag==V_MAP&&!strcmp(name,"remove")){if(argc)map_remove(r,argv[0]);return r;}
    fprintf(stderr,"piskra: unknown method '%s'\n",name);exit(1);
}
static Entry *env_visible_entry(PEnv *env,long long index){P_LOCK(envMutex);for(PEnv *scope=env;scope;scope=scope->parent)for(Entry *item=scope->first;item;item=item->next){int shadowed=0;for(PEnv *near=env;near!=scope;near=near->parent)if(entry_find(near->first,item->key)){shadowed=1;break;}if(!shadowed){if(index--==0){P_UNLOCK(envMutex);return item;}}}P_UNLOCK(envMutex);return NULL;}
static long long env_visible_count(PEnv *env){long long count=0;while(env_visible_entry(env,count))count++;return count;}
long long p_count(PValue *v){if(!v)return 0;if(v->tag==V_LIST){P_LOCK(valueMutex);long long n=(long long)v->as.list.len;P_UNLOCK(valueMutex);return n;}if(v->tag==V_MAP){if(v->as.map.viewEnv)return env_visible_count(v->as.map.viewEnv);P_LOCK(valueMutex);long long n=(long long)v->as.map.len;P_UNLOCK(valueMutex);return n;}if(v->tag==V_STRING)return (long long)strlen(v->as.string);return 0;}
long long p_iter_count(PValue *v){return p_count(v);}
PValue *p_iter_key(PValue *v,long long i){if(!v)return p_nil();if(v->tag==V_LIST)return p_int(i+1);if(v->tag==V_MAP){if(v->as.map.viewEnv){Entry *e=env_visible_entry(v->as.map.viewEnv,i);return e?p_string(e->key):p_nil();}P_LOCK(valueMutex);Entry *e=v->as.map.first;for(long long n=0;e&&n<i;n++)e=e->next;PValue *key=e?e->keyValue:p_nil();P_UNLOCK(valueMutex);return key;}return p_nil();}
PValue *p_iter_value(PValue *v,long long i){if(!v)return p_nil();if(v->tag==V_LIST)return list_at(v,i+1);if(v->tag==V_MAP){if(v->as.map.viewEnv){Entry *e=env_visible_entry(v->as.map.viewEnv,i);return e?p_env_get(v->as.map.viewEnv,e->key):p_nil();}P_LOCK(valueMutex);Entry *e=v->as.map.first;for(long long n=0;e&&n<i;n++)e=e->next;PValue *value=e?e->value:p_nil();P_UNLOCK(valueMutex);return value;}return p_nil();}
void p_env_bind_iter(PEnv *env,PValue *sequence,long long index,const char *first,const char *second,long pair){
    PValue *firstValue=NULL,*secondValue=NULL;
    if(first&&first[0])firstValue=pair?p_iter_key(sequence,index):p_iter_value(sequence,index);
    if(second&&second[0])secondValue=p_iter_value(sequence,index);
    P_LOCK(envMutex);
    Entry **link=&env->first;
    while(*link){Entry *item=*link;int keep=(first&&first[0]&&!strcmp(item->key,first))||(second&&second[0]&&!strcmp(item->key,second));if(keep){link=&item->next;continue;}*link=item->next;p_free(item->key);p_free(item);}
    const char *names[2]={first,second};PValue *values[2]={firstValue,secondValue};
    for(int i=0;i<2;i++)if(names[i]&&names[i][0]){Entry *item=entry_find(env->first,names[i]);if(item){if(item->alias)*item->alias=values[i]?values[i]:p_nil();else item->value=values[i]?values[i]:p_nil();}else{item=(Entry *)p_alloc(sizeof(Entry));item->key=(char *)names[i];item->value=values[i]?values[i]:p_nil();item->next=env->first;env->first=item;}}
    P_UNLOCK(envMutex);
}
PValue *p_iter_unpack(PValue *v,long long i,long long target){if(!v)return p_nil();if(v->tag==V_MAP)return target==0?p_iter_key(v,i):target==1?p_iter_value(v,i):p_nil();if(v->tag==V_LIST){PValue *item=p_iter_value(v,i);return p_index(item,p_int(target+1));}return p_nil();}
PValue *p_print_values(long argc,PValue **argv){P_LOCK(printMutex);for(int i=0;i<argc;i++){ if(i)fputc('\t',stdout);PValue *v=argv[i];if(!v||v->tag==V_NIL)fputs("nil",stdout);else if(v->tag==V_STRING)fputs(v->as.string,stdout);else if(v->tag==V_INT)printf("%lld",v->as.integer);else if(v->tag==V_FLOAT)printf("%.15g",v->as.real);else if(v->tag==V_BOOL)fputs(v->as.boolean?"true":"false",stdout);else if(v->tag==V_LIST)fputs("<list>",stdout);else if(v->tag==V_MAP)fputs("<map>",stdout);else if(v->tag==V_TASK)fputs("<task>",stdout);else fputs("<function>",stdout);}fputc('\n',stdout);fflush(stdout);P_UNLOCK(printMutex);return p_nil();}
PValue *p_nil_value(void){return p_nil();}
PValue *p_arg(PValue **argv,long index,long argc){return argv&&index>=0&&index<argc?argv[index]:p_nil();}
typedef struct { PValue **from; PValue **to; size_t len,cap; } CloneMemo;
static PValue *clone_value(PValue *value,CloneMemo *memo){if(!value||value->tag==V_NIL)return p_nil();if(value->tag==V_FUNCTION||value->tag==V_TASK)return value;
/* Immutable values are shared instead of copied: ints, floats, booleans and
   strings have no observable identity and the runtime never mutates strings
   in place, so a deep copy would be unobservable. */
if(value->tag==V_INT||value->tag==V_FLOAT||value->tag==V_BOOL||value->tag==V_STRING)return value;
for(size_t i=0;i<memo->len;i++)if(memo->from[i]==value)return memo->to[i];PValue *copy=NULL;switch(value->tag){case V_INT:copy=p_int(value->as.integer);break;case V_FLOAT:copy=p_float(value->as.real);break;case V_BOOL:copy=p_bool(value->as.boolean);break;case V_STRING:copy=p_string(value->as.string);break;case V_LIST:copy=p_list();break;case V_MAP:copy=p_map();break;default:return value;}if(memo->len==memo->cap){size_t cap=memo->cap?memo->cap*2:16;PValue **from=(PValue **)realloc(memo->from,cap*sizeof(PValue *));PValue **to=(PValue **)realloc(memo->to,cap*sizeof(PValue *));if(!from||!to)out_of_memory();memo->from=from;memo->to=to;memo->cap=cap;}memo->from[memo->len]=value;memo->to[memo->len++]=copy;if(value->tag==V_LIST){
    PValue *src=value;
    if(src->as.list.integerOnly){
        /* Copy-on-write share for int lists: elements are raw values, so
           sharing the array cannot alias any object. O(1) instead of a deep
           copy; the first mutation of either PValue unshares. */
        copy->as.list=src->as.list;
        src->as.list.rc=src->as.list.rc?src->as.list.rc+1:2;
        copy->as.list.rc=src->as.list.rc;
    }else{
        /* Boxed lists may contain nested lists/maps, which must stay
           independent: memo-clone each element (nested int lists COW-share
           through the branch above, maps deep-copy as before). */
        copy->as.list.integerOnly=0;
        copy->as.list.width=0;
        copy->as.list.len=src->as.list.len;
        copy->as.list.cap=src->as.list.cap;
        copy->as.list.intItems=NULL;
        if(src->as.list.cap&&src->as.list.items){
            copy->as.list.items=p_alloc(src->as.list.cap*sizeof(PValue*));
            for(size_t i=0;i<src->as.list.len;i++)copy->as.list.items[i]=clone_value(src->as.list.items[i],memo);
        }else copy->as.list.items=NULL;
    }
}else if(value->tag==V_MAP){long long count=p_count(value);for(long long i=0;i<count;i++){PValue *sourceKey=p_iter_key(value,i);PValue *key=clone_value(sourceKey,memo);if(value->as.map.viewEnv&&sourceKey&&sourceKey->tag==V_STRING){p_free(sourceKey->as.string);p_free(sourceKey);}PValue *item=clone_value(p_iter_value(value,i),memo);map_set_value(copy,key,item);}}return copy;}
static void *task_worker(void *opaque) {
    PTask *task=(PTask *)opaque;
    insideTask=1;
    PValue *fn=task->function;
    task->result=fn->as.function.call(fn->as.function.env,task->argc,task->args);
    if(!task->result)task->result=p_nil();
    free(task->args);task->args=NULL;
    pthread_mutex_lock(&task->mutex);task->finished=1;pthread_cond_broadcast(&task->completed);pthread_mutex_unlock(&task->mutex);
    insideTask=0;
    return NULL;
}
PValue *p_spawn(PValue *fn,long argc,PValue **argv,long parallel) {
    /* From this point on other threads may exist: turn on real locking for
       every runtime mutex, permanently (the flag is never cleared). */
    p_locks_active = 1;
    if(!fn||fn->tag!=V_FUNCTION||!fn->as.function.call){fprintf(stderr,"piskra: spawn expects a function call\n");exit(1);}
    if(argc<0){fprintf(stderr,"piskra: invalid async argument count\n");exit(1);}
    for(long i=0;i<fn->as.function.paramCount;i++)if(fn->as.function.referenceFlags&&fn->as.function.referenceFlags[i]=='1'){fprintf(stderr,"piskra: async tasks cannot use reference parameters\n");exit(1);}
    PValue **args=argc?(PValue **)calloc((size_t)argc,sizeof(PValue *)):NULL;
    if(argc&&!args)out_of_memory();
    CloneMemo memo={0};
    for(long i=0;i<argc;i++){PValue *arg=argv?argv[i]:p_nil();PValue *source=arg&&arg->tag==V_REF?*arg->as.reference.slot:arg;args[i]=clone_value(source,&memo);if(arg&&arg->tag==V_REF)p_free(arg);}
    free(memo.from);free(memo.to);
    PTask *task=(PTask *)calloc(1,sizeof(PTask));
    if(!task)out_of_memory();
    pthread_mutex_init(&task->mutex,NULL);pthread_cond_init(&task->completed,NULL);
    task->function=fn;task->args=args;task->argc=argc;task->parallel=!!parallel;
    PValue *handle=new_value(V_TASK);handle->as.task=task;
    P_LOCK(taskMutex);
    if(shuttingDown){P_UNLOCK(taskMutex);p_free(handle);free(args);pthread_cond_destroy(&task->completed);pthread_mutex_destroy(&task->mutex);free(task);fprintf(stderr,"piskra: cannot spawn while shutting down\n");exit(1);}
    int status=pthread_create(&task->thread,NULL,task_worker,task);
    if(status==0){task->next=tasks;tasks=task;}
    P_UNLOCK(taskMutex);
    if(status!=0){p_free(handle);free(args);pthread_cond_destroy(&task->completed);pthread_mutex_destroy(&task->mutex);free(task);fprintf(stderr,"piskra: failed to create native task (%d)\n",status);exit(1);}
    return handle;
}
PValue *p_await(PValue *value) {
    if(!value||value->tag!=V_TASK){fprintf(stderr,"piskra: await expects a task\n");exit(1);}
    PTask *task=value->as.task;
    join_task(task);
    return task->result?task->result:p_nil();
}
PValue *p_call(PValue *fn,long argc,PValue **argv){if(!fn||fn->tag!=V_FUNCTION||!fn->as.function.call){fprintf(stderr,"piskra: attempt to call a non-function\n");exit(1);}if(argc<0){fprintf(stderr,"piskra: invalid argument count\n");exit(1);}
/* Fast path: when no argument is a reference and no argument needs a deep
   copy (immutable values are shared), hand the caller's argument vector
   straight to the callee — no allocation, no clone, no memo. */
{
    int direct=1;
    for(long i=0;i<argc&&direct;i++){
        PValue *arg=argv?argv[i]:p_nil();
        if(arg&&arg->tag==V_REF)direct=0;
        else if(fn->as.function.copyArgs&&arg&&(arg->tag==V_LIST||arg->tag==V_MAP))direct=0;
    }
    if(direct)return fn->as.function.call(fn->as.function.env,argc,argv);
}
PValue **actual=argc?(PValue **)calloc((size_t)argc,sizeof(PValue *)):NULL;if(argc&&!actual)out_of_memory();CloneMemo memo={0};for(long i=0;i<argc;i++){PValue *arg=argv?argv[i]:p_nil();int byReference=i<fn->as.function.paramCount&&fn->as.function.referenceFlags&&fn->as.function.referenceFlags[i]=='1';if(byReference){if(!arg||arg->tag!=V_REF){fprintf(stderr,"piskra: reference parameter %ld requires a variable argument\n",i+1);exit(1);}actual[i]=arg;}else{PValue *source=arg&&arg->tag==V_REF?*arg->as.reference.slot:arg;actual[i]=fn->as.function.copyArgs?clone_value(source,&memo):source;if(arg&&arg->tag==V_REF)p_free(arg);}}PValue *result=fn->as.function.call(fn->as.function.env,argc,actual);for(long i=0;i<argc;i++)if(actual[i]&&actual[i]->tag==V_REF)p_free(actual[i]);free(actual);free(memo.from);free(memo.to);return result;}
static PValue *bi_range(PEnv *e,long n,PValue **a){(void)e;if(n<1||n>3){fprintf(stderr,"piskra: range expects one to three arguments\n");exit(1);}long long start=0,end=integer(a[0]),step=1;if(n>=2){start=end;end=integer(a[1]);}if(n==3)step=integer(a[2]);if(step==0){fprintf(stderr,"piskra: range step cannot be zero\n");exit(1);}PValue *items=p_list();for(long long value=start;step>0?value<end:value>end;){p_list_push_int(items,value);if((step>0&&value>LLONG_MAX-step)||(step<0&&value<LLONG_MIN-step))break;value+=step;}return items;}
static PValue *bi_print(PEnv *e,long n,PValue **a){(void)e;return p_print_values(n,a);}
static PValue *bi_len(PEnv *e,long n,PValue **a){(void)e;return p_int(n?p_count(a[0]):0);}
static PValue *bi_str(PEnv *e,long n,PValue **a){(void)e;return n?p_to_string(a[0]):p_string("");}
static PValue *bi_int(PEnv *e,long n,PValue **a){(void)e;return p_int(n?integer(a[0]):0);}
static PValue *bi_float(PEnv *e,long n,PValue **a){(void)e;return p_float(n?number(a[0]):0);}
static PValue *bi_push(PEnv *e,long n,PValue **a){(void)e;if(n>1){PValue *list=a[0]&&a[0]->tag==V_REF?*a[0]->as.reference.slot:a[0];p_list_add(list,a[1]);}return p_nil();}
/* p_list_pop: the pop builtin's body, also called directly by the compiler's
   pop(...) intrinsic so stable programs skip the p_call/env round trip. */
PValue *p_list_pop(PValue *list){
    if(!list||list->tag!=V_LIST)return p_nil();
    P_LOCK(valueMutex);
    if(!list->as.list.len){P_UNLOCK(valueMutex);return p_nil();}
    size_t last=list->as.list.len;PValue *v;
    if(list->as.list.integerOnly)v=p_int(load_int_raw(list->as.list.intItems,last-1,list->as.list.width));else v=list->as.list.items[last-1];
    list_remove_at_unlocked(list,(long long)last);P_UNLOCK(valueMutex);return v;
}
static PValue *bi_pop(PEnv *e,long n,PValue **a){
    (void)e;PValue *list=n&&a[0]&&a[0]->tag==V_REF?*a[0]->as.reference.slot:(n?a[0]:NULL);
    return p_list_pop(list);
}
/* ===================== extended standard library =====================
   Free functions with lowerCamalCase names (indexOf, startsWith), matching
   the language's philosophy: polymorphic where natural (type, indexOf, has,
   get, concat), read-only functions return new values, mutation stays with
   push/pop/delete, and hot paths are allocation-conscious. */

/* ---- type(): shared static singletons — zero allocation per call ---- */
static PValue typeSingletonNil, typeSingletonNumber, typeSingletonBoolean,
              typeSingletonString, typeSingletonList, typeSingletonMap,
              typeSingletonFunction, typeSingletonTask;
static pthread_once_t typeSingletonOnce = PTHREAD_ONCE_INIT;
static void init_type_singletons(void) {
    typeSingletonNil.tag = V_STRING; typeSingletonNil.as.string = (char *)"nil";
    typeSingletonNumber.tag = V_STRING; typeSingletonNumber.as.string = (char *)"number";
    typeSingletonBoolean.tag = V_STRING; typeSingletonBoolean.as.string = (char *)"boolean";
    typeSingletonString.tag = V_STRING; typeSingletonString.as.string = (char *)"string";
    typeSingletonList.tag = V_STRING; typeSingletonList.as.string = (char *)"list";
    typeSingletonMap.tag = V_STRING; typeSingletonMap.as.string = (char *)"map";
    typeSingletonFunction.tag = V_STRING; typeSingletonFunction.as.string = (char *)"function";
    typeSingletonTask.tag = V_STRING; typeSingletonTask.as.string = (char *)"task";
}
/* Shared by bi_type() and the codegen intrinsic (which skips env_get+p_call).
   Singletons are static PValues: p_free on them is a registered-heap no-op. */
PValue *p_type_of(PValue *v) {
    pthread_once(&typeSingletonOnce, init_type_singletons);
    switch (v ? v->tag : V_NIL) {
        case V_INT: case V_FLOAT: return &typeSingletonNumber;
        case V_BOOL: return &typeSingletonBoolean;
        case V_STRING: return &typeSingletonString;
        case V_LIST: return &typeSingletonList;
        case V_MAP: return &typeSingletonMap;
        case V_FUNCTION: return &typeSingletonFunction;
        case V_TASK: return &typeSingletonTask;
        default: return &typeSingletonNil;
    }
}
/* Fast path for type(nativeInt) — skips boxing the integer into a PValue. */
PValue *p_type_of_int(long long v) {
    (void)v;
    pthread_once(&typeSingletonOnce, init_type_singletons);
    return &typeSingletonNumber;
}
static PValue *bi_type(PEnv *e,long n,PValue **a){(void)e;return p_type_of(n?a[0]:NULL);}

/* ---- shared helpers ---- */
static void exit_error(const char *msg) {
    fprintf(stderr, "piskra: %s\n", msg);
    exit(1);
}
static PValue *require_list(PValue *v, const char *who) {
    if (!v || v->tag != V_LIST) { char msg[64]; snprintf(msg,sizeof msg,"%s expects a list",who); exit_error(msg); }
    return v;
}
static PValue *string_from_range(const char *s, size_t len) {
    PValue *v = new_value(V_STRING);
    char *buf = (char *)p_alloc(len + 1);
    memcpy(buf, s, len); buf[len] = '\0';
    v->as.string = buf;
    return v;
}
/* Total order for sorting/min/max: numbers numerically, strings bytewise,
   everything else by kind rank — deterministic for mixed lists. */
static int pvalue_order(PValue *a, PValue *b) {
    if (!a) a = p_nil();
    if (!b) b = p_nil();
    int an = a->tag == V_INT || a->tag == V_FLOAT;
    int bn = b->tag == V_INT || b->tag == V_FLOAT;
    if (an && bn) { double x = number(a), y = number(b); return x < y ? -1 : x > y ? 1 : 0; }
    if (an) return -1;
    if (bn) return 1;
    if (a->tag == V_STRING && b->tag == V_STRING) return strcmp(a->as.string, b->as.string);
    static const int rank[] = {0,1,1,2,3,4,5,6,7,8}; /* nil,int/float,bool,str,list,map,fn,ref,task */
    int ra = (a->tag >= 0 && a->tag <= V_TASK) ? rank[a->tag] : 7;
    int rb = (b->tag >= 0 && b->tag <= V_TASK) ? rank[b->tag] : 7;
    return ra < rb ? -1 : ra > rb ? 1 : 0;
}
static void pswap_val(PValue **x, PValue **y) { PValue *t = *x; *x = *y; *y = t; }
/* Median-of-3 quicksort with an insertion-sort cutoff — no allocation. */
static void psort_values(PValue **a, long n) {
    if (n < 2) return;
    if (n <= 24) {
        for (long i = 1; i < n; i++) {
            PValue *k = a[i]; long j = i - 1;
            while (j >= 0 && pvalue_order(a[j], k) > 0) { a[j + 1] = a[j]; j--; }
            a[j + 1] = k;
        }
        return;
    }
    long m = n / 2;
    if (pvalue_order(a[m], a[0]) < 0) pswap_val(&a[m], &a[0]);
    if (pvalue_order(a[n-1], a[0]) < 0) pswap_val(&a[n-1], &a[0]);
    if (pvalue_order(a[n-1], a[m]) < 0) pswap_val(&a[n-1], &a[m]);
    PValue *pivot = a[m];
    long i = 0, j = n - 1;
    for (;;) {
        while (pvalue_order(a[i], pivot) < 0) i++;
        while (pvalue_order(a[j], pivot) > 0) j--;
        if (i >= j) break;
        pswap_val(&a[i], &a[j]); i++; j--;
    }
    psort_values(a, j + 1);
    psort_values(a + i, n - i);
}
static void psort_longs(long long *a, long n) {
    if (n < 2) return;
    if (n <= 24) {
        for (long i = 1; i < n; i++) {
            long long k = a[i]; long j = i - 1;
            while (j >= 0 && a[j] > k) { a[j + 1] = a[j]; j--; }
            a[j + 1] = k;
        }
        return;
    }
    long m = n / 2;
    if (a[m] < a[0]) { long long t = a[m]; a[m] = a[0]; a[0] = t; }
    if (a[n-1] < a[0]) { long long t = a[n-1]; a[n-1] = a[0]; a[0] = t; }
    if (a[n-1] < a[m]) { long long t = a[n-1]; a[n-1] = a[m]; a[m] = t; }
    long long pivot = a[m];
    long i = 0, j = n - 1;
    for (;;) {
        while (a[i] < pivot) i++;
        while (a[j] > pivot) j--;
        if (i >= j) break;
        long long t = a[i]; a[i] = a[j]; a[j] = t; i++; j--;
    }
    psort_longs(a, j + 1);
    psort_longs(a + i, n - i);
}
/* Copy a list's elements out under one lock (width-aware for packed ints),
   then append to `out` with the lock released — safe with p_list_* calls. */
static void list_append_all(PValue *out, PValue *src) {
    P_LOCK(valueMutex);
    size_t len = src->as.list.len;
    int io = src->as.list.integerOnly;
    if (io) {
        long long *tmp = len ? (long long *)p_alloc(len * sizeof(long long)) : NULL;
        for (size_t i = 0; i < len; i++) tmp[i] = load_int_raw(src->as.list.intItems, i, src->as.list.width);
        P_UNLOCK(valueMutex);
        for (size_t i = 0; i < len; i++) p_list_push_int(out, tmp[i]);
        if (tmp) p_free(tmp);
    } else {
        PValue **tmp = len ? (PValue **)p_alloc(len * sizeof(PValue *)) : NULL;
        for (size_t i = 0; i < len; i++) tmp[i] = src->as.list.items[i];
        P_UNLOCK(valueMutex);
        for (size_t i = 0; i < len; i++) p_list_add(out, tmp[i]);
        if (tmp) p_free(tmp);
    }
}
/* 1-based index of the first element equal to needle, or 0. Never holds
   valueMutex across equal()/allocation. */
static long long list_index_of(PValue *list, PValue *needle) {
    P_LOCK(valueMutex);
    size_t len = list->as.list.len;
    int io = list->as.list.integerOnly;
    if (io && needle && needle->tag == V_INT) {
        long long want = needle->as.integer;
        long long found = 0;
        for (size_t i = 0; i < len; i++)
            if (load_int_raw(list->as.list.intItems, i, list->as.list.width) == want) { found = (long long)i + 1; break; }
        P_UNLOCK(valueMutex);
        return found;
    }
    if (io && needle && needle->tag == V_FLOAT) {
        double want = needle->as.real;
        long long found = 0;
        for (size_t i = 0; i < len; i++)
            if ((double)load_int_raw(list->as.list.intItems, i, list->as.list.width) == want) { found = (long long)i + 1; break; }
        P_UNLOCK(valueMutex);
        return found;
    }
    if (io) { /* exotic needle on a packed list: box candidates one at a time */
        P_UNLOCK(valueMutex);
        for (size_t i = 0; i < len; i++) {
            P_LOCK(valueMutex);
            long long raw = load_int_raw(list->as.list.intItems, i, list->as.list.width);
            P_UNLOCK(valueMutex);
            PValue *cand = p_int(raw);
            int hit = equal(cand, needle);
            p_free(cand);
            if (hit) return (long long)i + 1;
        }
        return 0;
    }
    PValue **tmp = len ? (PValue **)p_alloc(len * sizeof(PValue *)) : NULL;
    for (size_t i = 0; i < len; i++) tmp[i] = list->as.list.items[i];
    P_UNLOCK(valueMutex);
    long long found = 0;
    for (size_t i = 0; i < len; i++)
        if (equal(tmp[i], needle)) { found = (long long)i + 1; break; }
    if (tmp) p_free(tmp);
    return found;
}

/* ---- list functions ---- */
static PValue *bi_sort(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    PValue *src = require_list(a[0], "sort");
    PValue *out = p_list();
    P_LOCK(valueMutex);
    size_t len = src->as.list.len;
    int io = src->as.list.integerOnly;
    if (io) {
        long long *tmp = len ? (long long *)p_alloc(len * sizeof(long long)) : NULL;
        for (size_t i = 0; i < len; i++) tmp[i] = load_int_raw(src->as.list.intItems, i, src->as.list.width);
        P_UNLOCK(valueMutex);
        psort_longs(tmp, (long)len);
        for (size_t i = 0; i < len; i++) p_list_push_int(out, tmp[i]);
        if (tmp) p_free(tmp);
    } else {
        PValue **tmp = len ? (PValue **)p_alloc(len * sizeof(PValue *)) : NULL;
        for (size_t i = 0; i < len; i++) tmp[i] = src->as.list.items[i];
        P_UNLOCK(valueMutex);
        psort_values(tmp, (long)len);
        for (size_t i = 0; i < len; i++) p_list_add(out, tmp[i]);
        if (tmp) p_free(tmp);
    }
    return out;
}
static PValue *bi_reverse(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    PValue *src = require_list(a[0], "reverse");
    PValue *out = p_list();
    P_LOCK(valueMutex);
    size_t len = src->as.list.len;
    int io = src->as.list.integerOnly;
    if (io) {
        long long *tmp = len ? (long long *)p_alloc(len * sizeof(long long)) : NULL;
        for (size_t i = 0; i < len; i++) tmp[i] = load_int_raw(src->as.list.intItems, i, src->as.list.width);
        P_UNLOCK(valueMutex);
        for (size_t i = len; i > 0; i--) p_list_push_int(out, tmp[i - 1]);
        if (tmp) p_free(tmp);
    } else {
        PValue **tmp = len ? (PValue **)p_alloc(len * sizeof(PValue *)) : NULL;
        for (size_t i = 0; i < len; i++) tmp[i] = src->as.list.items[i];
        P_UNLOCK(valueMutex);
        for (size_t i = len; i > 0; i--) p_list_add(out, tmp[i - 1]);
        if (tmp) p_free(tmp);
    }
    return out;
}
static PValue *bi_slice(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "slice");
    long long from = n > 1 ? p_as_int(a[1]) : 1;
    P_LOCK(valueMutex);
    long long len = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    long long to = n > 2 ? p_as_int(a[2]) : len;
    if (from < 1) from = 1;
    if (to > len) to = len;
    PValue *out = p_list();
    for (long long i = from; i <= to; i++) p_list_add(out, list_at(src, i));
    return out;
}
static PValue *bi_concat(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("concat expects two lists or two strings");
    if (a[0] && a[0]->tag == V_STRING && a[1] && a[1]->tag == V_STRING)
        return p_concat(a[0], a[1]);
    if (a[0] && a[0]->tag == V_LIST && a[1] && a[1]->tag == V_LIST) {
        PValue *out = p_list();
        list_append_all(out, a[0]);
        list_append_all(out, a[1]);
        return out;
    }
    exit_error("concat expects two lists or two strings");
    return p_nil();
}
static PValue *bi_indexOf(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) return p_nil();
    if (a[0] && a[0]->tag == V_STRING) {
        PValue *nd = p_to_string(a[1]);
        const char *hit = strstr(a[0]->as.string, nd->as.string);
        PValue *r = hit ? p_int((long long)(hit - a[0]->as.string) + 1) : p_nil();
        discard_string_conversion(a[1], nd);
        return r;
    }
    if (a[0] && a[0]->tag == V_LIST) {
        long long idx = list_index_of(a[0], a[1]);
        return idx ? p_int(idx) : p_nil();
    }
    return p_nil();
}
static PValue *bi_has(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) return p_bool(0);
    if (a[0] && a[0]->tag == V_MAP) {
        if (a[0]->as.map.viewEnv) {
            PValue *k = p_to_string(a[1]);
            PValue **slot = env_slot(a[0]->as.map.viewEnv, k->as.string);
            int found = slot != NULL;
            discard_string_conversion(a[1], k);
            return p_bool(found);
        }
        P_LOCK(valueMutex);
        Entry *hit = map_find_value(a[0], a[1]);
        P_UNLOCK(valueMutex);
        return p_bool(hit != NULL);
    }
    if (a[0] && a[0]->tag == V_LIST) return p_bool(list_index_of(a[0], a[1]) > 0);
    return p_bool(0);
}
static PValue *bi_join(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "join");
    PValue *sepTemp = NULL;
    const char *sep = "";
    if (n > 1) { sepTemp = p_to_string(a[1]); sep = sepTemp->as.string; }
    PStringBuilder *b = p_string_builder_new(NULL);
    P_LOCK(valueMutex);
    long long count = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    for (long long i = 1; i <= count; i++) {
        if (i > 1) p_string_builder_append_literal(b, sep);
        PValue *v = list_at(src, i);
        PValue *sv = p_to_string(v);
        p_string_builder_append_literal(b, sv->as.string);
        discard_string_conversion(v, sv);
    }
    if (sepTemp) discard_string_conversion(a[1], sepTemp);
    return p_string_builder_value(b);
}
static PValue *bi_map_fn(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "map");
    if (n < 2) exit_error("map expects a list and a function");
    PValue *fn = a[1];
    PValue *out = p_list();
    P_LOCK(valueMutex);
    long long count = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    for (long long i = 1; i <= count; i++) {
        PValue *item = list_at(src, i);
        PValue *argv[1] = { item };
        p_list_add(out, p_call(fn, 1, argv));
    }
    return out;
}
static PValue *bi_filter(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "filter");
    if (n < 2) exit_error("filter expects a list and a function");
    PValue *fn = a[1];
    PValue *out = p_list();
    P_LOCK(valueMutex);
    long long count = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    for (long long i = 1; i <= count; i++) {
        PValue *item = list_at(src, i);
        PValue *argv[1] = { item };
        if (p_truthy(p_call(fn, 1, argv))) p_list_add(out, item);
    }
    return out;
}
static PValue *bi_reduce(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "reduce");
    if (n < 3) exit_error("reduce expects a list, a function and an initial value");
    PValue *fn = a[1];
    PValue *acc = a[2];
    P_LOCK(valueMutex);
    long long count = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    for (long long i = 1; i <= count; i++) {
        PValue *item = list_at(src, i);
        PValue *argv[2] = { acc, item };
        acc = p_call(fn, 2, argv);
    }
    return acc;
}
static PValue *bi_any(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "any");
    if (n < 2) exit_error("any expects a list and a function");
    PValue *fn = a[1];
    P_LOCK(valueMutex);
    long long count = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    for (long long i = 1; i <= count; i++) {
        PValue *argv[1] = { list_at(src, i) };
        if (p_truthy(p_call(fn, 1, argv))) return p_bool(1);
    }
    return p_bool(0);
}
static PValue *bi_all(PEnv *e, long n, PValue **a) {
    (void)e;
    PValue *src = require_list(a[0], "all");
    if (n < 2) exit_error("all expects a list and a function");
    PValue *fn = a[1];
    P_LOCK(valueMutex);
    long long count = (long long)src->as.list.len;
    P_UNLOCK(valueMutex);
    for (long long i = 1; i <= count; i++) {
        PValue *argv[1] = { list_at(src, i) };
        if (!p_truthy(p_call(fn, 1, argv))) return p_bool(0);
    }
    return p_bool(1);
}
static PValue *bi_sum(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    PValue *src = require_list(a[0], "sum");
    P_LOCK(valueMutex);
    size_t len = src->as.list.len;
    int io = src->as.list.integerOnly;
    if (io) { /* fast path: accumulate the packed representation directly */
        unsigned long long s = 0;
        for (size_t i = 0; i < len; i++) s += (unsigned long long)load_int_raw(src->as.list.intItems, i, src->as.list.width);
        P_UNLOCK(valueMutex);
        return p_int((long long)s);
    }
    PValue **tmp = len ? (PValue **)p_alloc(len * sizeof(PValue *)) : NULL;
    for (size_t i = 0; i < len; i++) tmp[i] = src->as.list.items[i];
    P_UNLOCK(valueMutex);
    /* mirror + semantics: integers accumulate exactly, non-numbers count as 0 */
    unsigned long long si = 0;
    double d = 0;
    int seenFloat = 0;
    for (size_t i = 0; i < len; i++) {
        PValue *v = tmp[i];
        if (!seenFloat && v && v->tag == V_INT) {
            si += (unsigned long long)v->as.integer;
        } else {
            if (!seenFloat) { seenFloat = 1; d = (double)(long long)si; }
            d += number(v);
        }
    }
    if (tmp) p_free(tmp);
    return seenFloat ? p_float(d) : p_int((long long)si);
}
static PValue *bi_min(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) return p_nil();
    if (n == 1 && a[0] && a[0]->tag == V_LIST) {
        P_LOCK(valueMutex);
        long long count = (long long)a[0]->as.list.len;
        P_UNLOCK(valueMutex);
        if (count < 1) return p_nil();
        PValue *best = list_at(a[0], 1);
        for (long long i = 2; i <= count; i++) {
            PValue *v = list_at(a[0], i);
            if (pvalue_order(v, best) < 0) best = v;
        }
        return best;
    }
    PValue *best = a[0];
    for (long long i = 1; i < n; i++)
        if (pvalue_order(a[i], best) < 0) best = a[i];
    return best;
}
static PValue *bi_max(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) return p_nil();
    if (n == 1 && a[0] && a[0]->tag == V_LIST) {
        P_LOCK(valueMutex);
        long long count = (long long)a[0]->as.list.len;
        P_UNLOCK(valueMutex);
        if (count < 1) return p_nil();
        PValue *best = list_at(a[0], 1);
        for (long long i = 2; i <= count; i++) {
            PValue *v = list_at(a[0], i);
            if (pvalue_order(v, best) > 0) best = v;
        }
        return best;
    }
    PValue *best = a[0];
    for (long long i = 1; i < n; i++)
        if (pvalue_order(a[i], best) > 0) best = a[i];
    return best;
}

/* ---- map functions ---- */
static PValue *bi_keys(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    if (!a[0] || (a[0]->tag != V_LIST && a[0]->tag != V_MAP))
        exit_error("keys expects a list or map");
    PValue *out = p_list();
    long long count = p_count(a[0]);
    for (long long i = 0; i < count; i++) p_list_add(out, p_iter_key(a[0], i));
    return out;
}
static PValue *bi_values(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    if (!a[0] || (a[0]->tag != V_LIST && a[0]->tag != V_MAP))
        exit_error("values expects a list or map");
    PValue *out = p_list();
    long long count = p_count(a[0]);
    for (long long i = 0; i < count; i++) p_list_add(out, p_iter_value(a[0], i));
    return out;
}
static PValue *bi_delete(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("delete expects a map and a key");
    PValue *m = a[0];
    if (!m || m->tag != V_MAP) exit_error("delete expects a map");
    if (m->as.map.viewEnv) exit_error("cannot delete from the globals view");
    P_LOCK(valueMutex);
    Entry *prev = NULL, *cur = m->as.map.first;
    while (cur) {
        if (equal(cur->keyValue, a[1])) {
            if (prev) prev->next = cur->next; else m->as.map.first = cur->next;
            if (!cur->next) m->as.map.last = prev;
            m->as.map.len--;
            m->as.map.gen++;
            PValue *removed = cur->value;
            p_free(cur->key);
            p_free(cur);
            P_UNLOCK(valueMutex);
            return removed;
        }
        prev = cur;
        cur = cur->next;
    }
    P_UNLOCK(valueMutex);
    return p_nil();
}
static PValue *bi_merge(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("merge expects two maps");
    if (!a[0] || a[0]->tag != V_MAP || !a[1] || a[1]->tag != V_MAP)
        exit_error("merge expects two maps");
    PValue *out = p_map();
    for (int which = 0; which < 2; which++) {
        PValue *m = a[which];
        long long count = p_count(m);
        for (long long i = 0; i < count; i++)
            map_set_value(out, p_iter_key(m, i), p_iter_value(m, i));
    }
    return out;
}
static PValue *bi_get(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("get expects a container and a key");
    PValue *c = a[0], *k = a[1];
    PValue *dflt = n > 2 ? a[2] : p_nil();
    if (c && c->tag == V_MAP) {
        if (c->as.map.viewEnv) {
            PValue *ks = p_to_string(k);
            PValue **slot = env_slot(c->as.map.viewEnv, ks->as.string);
            PValue *r = slot ? *slot : dflt;
            discard_string_conversion(k, ks);
            return r;
        }
        P_LOCK(valueMutex);
        Entry *hit = map_find_value(c, k);
        PValue *r = hit ? hit->value : dflt;
        P_UNLOCK(valueMutex);
        return r;
    }
    if (c && c->tag == V_LIST) {
        long long idx = p_as_int(k);
        P_LOCK(valueMutex);
        long long len = (long long)c->as.list.len;
        P_UNLOCK(valueMutex);
        if (idx >= 1 && idx <= len) return list_at(c, idx);
        return dflt;
    }
    if (c && c->tag == V_STRING) {
        long long idx = p_as_int(k);
        long long len = (long long)strlen(c->as.string);
        if (idx >= 1 && idx <= len) return string_from_range(c->as.string + idx - 1, 1);
        return dflt;
    }
    return dflt;
}

/* ---- string functions ---- */
static PValue *bi_split(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("split expects a string and a separator");
    PValue *sv = p_to_string(a[0]);
    PValue *sepv = p_to_string(a[1]);
    const char *s = sv->as.string, *sep = sepv->as.string;
    PValue *out = p_list();
    if (!*sep) {
        for (const char *p = s; *p; p++) p_list_add(out, string_from_range(p, 1));
    } else {
        size_t seplen = strlen(sep);
        const char *p = s;
        for (;;) {
            const char *hit = strstr(p, sep);
            if (!hit) { p_list_add(out, p_string(p)); break; }
            p_list_add(out, string_from_range(p, (size_t)(hit - p)));
            p = hit + seplen;
        }
    }
    discard_string_conversion(a[0], sv);
    discard_string_conversion(a[1], sepv);
    return out;
}
static PValue *bi_trim(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("trim expects a string");
    PValue *sv = p_to_string(a[0]);
    const char *s = sv->as.string;
    size_t len = strlen(s);
    size_t start = 0, end = len;
    while (start < end && (s[start]==' '||s[start]=='\t'||s[start]=='\n'||s[start]=='\r'||s[start]=='\v'||s[start]=='\f')) start++;
    while (end > start && (s[end-1]==' '||s[end-1]=='\t'||s[end-1]=='\n'||s[end-1]=='\r'||s[end-1]=='\v'||s[end-1]=='\f')) end--;
    PValue *r = string_from_range(s + start, end - start);
    discard_string_conversion(a[0], sv);
    return r;
}
static PValue *bi_replace(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 3) exit_error("replace expects a string, a pattern and a replacement");
    PValue *sv = p_to_string(a[0]);
    PValue *fv = p_to_string(a[1]);
    PValue *tv = p_to_string(a[2]);
    const char *s = sv->as.string, *from = fv->as.string, *to = tv->as.string;
    PStringBuilder *b = p_string_builder_new(NULL);
    if (!*from) {
        p_string_builder_append_literal(b, s);
    } else {
        size_t fromlen = strlen(from);
        const char *p = s;
        for (;;) {
            const char *hit = strstr(p, from);
            if (!hit) { p_string_builder_append_literal(b, p); break; }
            size_t part = (size_t)(hit - p);
            char *buf = (char *)p_alloc(part + 1);
            memcpy(buf, p, part); buf[part] = '\0';
            p_string_builder_append_literal(b, buf);
            p_free(buf);
            p_string_builder_append_literal(b, to);
            p = hit + fromlen;
        }
    }
    PValue *r = p_string_builder_value(b);
    discard_string_conversion(a[0], sv);
    discard_string_conversion(a[1], fv);
    discard_string_conversion(a[2], tv);
    return r;
}
static PValue *bi_startsWith(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("startsWith expects two strings");
    PValue *sv = p_to_string(a[0]);
    PValue *pv = p_to_string(a[1]);
    size_t sl = strlen(sv->as.string), pl = strlen(pv->as.string);
    int ok = sl >= pl && memcmp(sv->as.string, pv->as.string, pl) == 0;
    discard_string_conversion(a[0], sv);
    discard_string_conversion(a[1], pv);
    return p_bool(ok);
}
static PValue *bi_endsWith(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("endsWith expects two strings");
    PValue *sv = p_to_string(a[0]);
    PValue *pv = p_to_string(a[1]);
    size_t sl = strlen(sv->as.string), pl = strlen(pv->as.string);
    int ok = sl >= pl && memcmp(sv->as.string + (sl - pl), pv->as.string, pl) == 0;
    discard_string_conversion(a[0], sv);
    discard_string_conversion(a[1], pv);
    return p_bool(ok);
}
static PValue *bi_toLower(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("toLower expects a string");
    PValue *sv = p_to_string(a[0]);
    size_t len = strlen(sv->as.string);
    PValue *v = new_value(V_STRING);
    char *buf = (char *)p_alloc(len + 1);
    for (size_t i = 0; i < len; i++) {
        char c = sv->as.string[i];
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    buf[len] = '\0';
    v->as.string = buf;
    discard_string_conversion(a[0], sv);
    return v;
}
static PValue *bi_toUpper(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("toUpper expects a string");
    PValue *sv = p_to_string(a[0]);
    size_t len = strlen(sv->as.string);
    PValue *v = new_value(V_STRING);
    char *buf = (char *)p_alloc(len + 1);
    for (size_t i = 0; i < len; i++) {
        char c = sv->as.string[i];
        buf[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    buf[len] = '\0';
    v->as.string = buf;
    discard_string_conversion(a[0], sv);
    return v;
}
static PValue *bi_repeat(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("repeat expects a string and a count");
    PValue *sv = p_to_string(a[0]);
    long long times = p_as_int(a[1]);
    size_t len = strlen(sv->as.string);
    if (times <= 0 || !len) {
        discard_string_conversion(a[0], sv);
        return p_string("");
    }
    if ((size_t)times > (SIZE_MAX - 1) / len) out_of_memory();
    size_t total = len * (size_t)times;
    PValue *v = new_value(V_STRING);
    char *buf = (char *)p_alloc(total + 1);
    for (long long i = 0; i < times; i++) memcpy(buf + (size_t)i * len, sv->as.string, len);
    buf[total] = '\0';
    v->as.string = buf;
    discard_string_conversion(a[0], sv);
    return v;
}
static PValue *bi_substring(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("substring expects a string");
    PValue *sv = p_to_string(a[0]);
    long long len = (long long)strlen(sv->as.string);
    long long from = n > 1 ? p_as_int(a[1]) : 1;
    long long to = n > 2 ? p_as_int(a[2]) : len;
    if (from < 1) from = 1;
    if (to > len) to = len;
    PValue *r = from <= to ? string_from_range(sv->as.string + from - 1, (size_t)(to - from + 1))
                           : p_string("");
    discard_string_conversion(a[0], sv);
    return r;
}
static PValue *bi_ord(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("ord expects a string");
    PValue *sv = p_to_string(a[0]);
    long long len = (long long)strlen(sv->as.string);
    long long idx = n > 1 ? p_as_int(a[1]) : 1;
    PValue *r = (idx >= 1 && idx <= len) ? p_int((unsigned char)sv->as.string[idx - 1]) : p_nil();
    discard_string_conversion(a[0], sv);
    return r;
}
static PValue *bi_chr(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("chr expects a number");
    long long code = p_as_int(a[0]);
    if (code < 0 || code > 255) exit_error("chr expects a number from 0 to 255");
    char s[2];
    s[0] = (char)(unsigned char)code;
    s[1] = '\0';
    return p_string(s);
}

/* ---- misc / math functions ---- */
static PValue *bi_abs(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("abs expects a number");
    PValue *v = a[0];
    if (v->tag == V_INT) {
        long long x = v->as.integer;
        if (x >= 0) return v;
        return p_int((long long)(0ULL - (unsigned long long)x)); /* -x without UB at LLONG_MIN */
    }
    return p_float(fabs(number(v)));
}
static PValue *bi_floor(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("floor expects a number");
    PValue *v = a[0];
    if (v->tag == V_INT) return v;
    double d = number(v);
    if (!isfinite(d) || fabs(d) >= 9.2e18) return p_float(d);
    return p_int((long long)floor(d));
}
static PValue *bi_ceil(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("ceil expects a number");
    PValue *v = a[0];
    if (v->tag == V_INT) return v;
    double d = number(v);
    if (!isfinite(d) || fabs(d) >= 9.2e18) return p_float(d);
    return p_int((long long)ceil(d));
}
static PValue *bi_round(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("round expects a number");
    PValue *v = a[0];
    if (v->tag == V_INT) return v;
    double d = number(v);
    if (!isfinite(d) || fabs(d) >= 9.2e18) return p_float(d);
    return p_int((long long)round(d)); /* half away from zero */
}
static PValue *bi_sqrt(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 1) exit_error("sqrt expects a number");
    return p_float(sqrt(number(a[0])));
}
static PValue *bi_pow(PEnv *e, long n, PValue **a) {
    (void)e;
    if (n < 2) exit_error("pow expects two numbers");
    return p_float(pow(number(a[0]), number(a[1])));
}
static PValue *bi_globals(PEnv *e,long n,PValue **a){(void)n;(void)a;return p_globals(e);}
/* Builtin registry: free functions (f(x)), lowerCamalCase for multi-word
   names, copyArgs=0 + no reference flags for read-only functions so direct
   calls take the fast path. */
void p_install_builtins(PEnv *env){
p_env_define(env,"range",p_function(bi_range,env,"",0,1));
p_env_define(env,"print",p_function(bi_print,env,"",0,1));
p_env_define(env,"puts",p_function(bi_print,env,"",0,1));
p_env_define(env,"len",p_function(bi_len,env,"",0,1));
p_env_define(env,"str",p_function(bi_str,env,"",0,1));
p_env_define(env,"int",p_function(bi_int,env,"",0,1));
p_env_define(env,"float",p_function(bi_float,env,"",0,1));
p_env_define(env,"push",p_function(bi_push,env,"10",2,1));
p_env_define(env,"pop",p_function(bi_pop,env,"1",1,1));
p_env_define(env,"type",p_function(bi_type,env,"",0,1));
p_env_define(env,"globals",p_function(bi_globals,env,"",0,1));
/* lists */
p_env_define(env,"sort",p_function(bi_sort,env,"",1,0));
p_env_define(env,"reverse",p_function(bi_reverse,env,"",1,0));
p_env_define(env,"slice",p_function(bi_slice,env,"",3,0));
p_env_define(env,"concat",p_function(bi_concat,env,"",2,0));
p_env_define(env,"indexOf",p_function(bi_indexOf,env,"",2,0));
p_env_define(env,"has",p_function(bi_has,env,"",2,0));
p_env_define(env,"join",p_function(bi_join,env,"",2,0));
p_env_define(env,"map",p_function(bi_map_fn,env,"",2,0));
p_env_define(env,"filter",p_function(bi_filter,env,"",2,0));
p_env_define(env,"reduce",p_function(bi_reduce,env,"",3,0));
p_env_define(env,"any",p_function(bi_any,env,"",2,0));
p_env_define(env,"all",p_function(bi_all,env,"",2,0));
p_env_define(env,"sum",p_function(bi_sum,env,"",1,0));
p_env_define(env,"min",p_function(bi_min,env,"",1,0));
p_env_define(env,"max",p_function(bi_max,env,"",1,0));
/* maps */
p_env_define(env,"keys",p_function(bi_keys,env,"",1,0));
p_env_define(env,"values",p_function(bi_values,env,"",1,0));
p_env_define(env,"delete",p_function(bi_delete,env,"",2,0));
p_env_define(env,"merge",p_function(bi_merge,env,"",2,0));
p_env_define(env,"get",p_function(bi_get,env,"",3,0));
/* strings */
p_env_define(env,"split",p_function(bi_split,env,"",2,0));
p_env_define(env,"trim",p_function(bi_trim,env,"",1,0));
p_env_define(env,"replace",p_function(bi_replace,env,"",3,0));
p_env_define(env,"startsWith",p_function(bi_startsWith,env,"",2,0));
p_env_define(env,"endsWith",p_function(bi_endsWith,env,"",2,0));
p_env_define(env,"toLower",p_function(bi_toLower,env,"",1,0));
p_env_define(env,"toUpper",p_function(bi_toUpper,env,"",1,0));
p_env_define(env,"repeat",p_function(bi_repeat,env,"",2,0));
p_env_define(env,"substring",p_function(bi_substring,env,"",3,0));
p_env_define(env,"ord",p_function(bi_ord,env,"",2,0));
p_env_define(env,"chr",p_function(bi_chr,env,"",1,0));
/* misc / math */
p_env_define(env,"abs",p_function(bi_abs,env,"",1,0));
p_env_define(env,"floor",p_function(bi_floor,env,"",1,0));
p_env_define(env,"ceil",p_function(bi_ceil,env,"",1,0));
p_env_define(env,"round",p_function(bi_round,env,"",1,0));
p_env_define(env,"sqrt",p_function(bi_sqrt,env,"",1,0));
p_env_define(env,"pow",p_function(bi_pow,env,"",2,0));
}

void p_div_zero(void){fprintf(stderr,"piskra: division by zero\n");exit(1);}
void p_mod_zero(void){fprintf(stderr,"piskra: modulo by zero\n");exit(1);}

/* Monomorphic inline cache for constant-key map reads. The cached entry
   pointer stays valid because maps are never freed (no collector yet) and
   every entry removal bumps map.gen, which invalidates the slot. */
PValue *p_ic_index(PValue *obj,const char *key,MapIC *ic){
    if(obj&&obj->tag==V_MAP&&!obj->as.map.viewEnv){
        P_LOCK(valueMutex);
        if(ic->map==obj&&ic->entry&&ic->gen==obj->as.map.gen){PValue *v=ic->entry->value;P_UNLOCK(valueMutex);return v;}
        Entry *e=map_find(obj,key);
        ic->map=obj;ic->entry=e;ic->gen=obj->as.map.gen;
        PValue *v=e?e->value:p_nil();
        P_UNLOCK(valueMutex);
        return v;
    }
    return p_index_string(obj,key);
}
PValue *p_ic_field(PValue *obj,const char *key,MapIC *ic){
    /* p_field gives "count" special meaning on maps, so never cache it. */
    if(obj&&obj->tag==V_MAP&&!obj->as.map.viewEnv&&strcmp(key,"count")){
        P_LOCK(valueMutex);
        if(ic->map==obj&&ic->entry&&ic->gen==obj->as.map.gen){PValue *v=ic->entry->value;P_UNLOCK(valueMutex);return v;}
        Entry *e=map_find(obj,key);
        ic->map=obj;ic->entry=e;ic->gen=obj->as.map.gen;
        PValue *v=e?e->value:p_nil();
        P_UNLOCK(valueMutex);
        return v;
    }
    return p_field(obj,key);
}
