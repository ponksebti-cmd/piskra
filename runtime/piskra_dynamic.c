#include "piskra_dynamic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <limits.h>
#include <pthread.h>

typedef enum { V_NIL, V_INT, V_FLOAT, V_BOOL, V_STRING, V_LIST, V_MAP, V_FUNCTION, V_REF, V_TASK } VTag;
typedef struct AllocNode { void *ptr; struct AllocNode *prev; struct AllocNode *next; struct AllocNode *hashNext; } AllocNode;
typedef struct Entry { char *key; PValue *keyValue; PValue *value; PValue **alias; struct Entry *next; } Entry;
typedef struct PTask PTask;
typedef struct Extension Extension;
struct PValue {
    VTag tag;
    union {
        long long integer;
        double real;
        int boolean;
        char *string;
        struct { PValue **items; long long *intItems; size_t len; size_t cap; int integerOnly; } list;
        struct { Entry *first; Entry *last; size_t len; PEnv *viewEnv; } map;
        struct { PFunction call; PEnv *env; const char *referenceFlags; long paramCount; int copyArgs; } function;
        struct { PValue **slot; } reference;
        PTask *task;
    } as;
};
struct PEnv { PEnv *parent; Entry *first; };
struct PStringBuilder { char *data; size_t len; size_t cap; };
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
    pthread_mutex_lock(&allocMutex);
    void *p = calloc(1, size ? size : 1);
    AllocNode *n = (AllocNode *)malloc(sizeof(AllocNode));
    if (!p || !n) { free(p); free(n); out_of_memory(); }
    if (!allocHashCap) rehash_allocs(1021);
    n->ptr = p; n->prev = NULL; n->next = allocs; if (allocs) allocs->prev = n; allocs = n;
    size_t b = ptr_bucket(p, allocHashCap); n->hashNext = allocHash[b]; allocHash[b] = n;
    allocCount++;
    if (allocCount > allocHashCap - allocHashCap / 4) rehash_allocs(allocHashCap * 2 + 1);
    pthread_mutex_unlock(&allocMutex);
    return p;
}
static void p_free(void *ptr) {
    if (!ptr) return;
    pthread_mutex_lock(&allocMutex);
    AllocNode **link = find_alloc_link(ptr);
    if (!link || !*link) { pthread_mutex_unlock(&allocMutex); return; }
    AllocNode *n = *link; *link = n->hashNext;
    if (n->prev) n->prev->next = n->next; else allocs = n->next;
    if (n->next) n->next->prev = n->prev;
    free(n->ptr); free(n); allocCount--;
    if (allocHashCap > 1021 && allocCount < allocHashCap / 8) {
        size_t cap = allocHashCap / 2;
        if (cap < 1021) cap = 1021;
        rehash_allocs(cap);
    }
    pthread_mutex_unlock(&allocMutex);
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
    pthread_mutex_lock(&taskMutex);
    shuttingDown = 1;
    PTask *task = tasks;
    pthread_mutex_unlock(&taskMutex);
    while (task) { PTask *next = task->next; join_task(task); pthread_cond_destroy(&task->completed); pthread_mutex_destroy(&task->mutex); free(task); task = next; }
    pthread_mutex_lock(&taskMutex); tasks = NULL; shuttingDown = 0; pthread_mutex_unlock(&taskMutex);
    pthread_mutex_lock(&extensionMutex); extensions = NULL; pthread_mutex_unlock(&extensionMutex);
    pthread_mutex_lock(&allocMutex);
    AllocNode *n = allocs;
    while (n) { AllocNode *next = n->next; free(n->ptr); free(n); n = next; }
    allocs = NULL; allocCount = 0;
    free(allocHash); allocHash = NULL; allocHashCap = 0;
    pthread_mutex_unlock(&allocMutex);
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
PStringBuilder *p_string_builder_new(PValue *initial) {
    PValue *text = initial && initial->tag == V_STRING ? initial : p_to_string(initial);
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
PValue *p_list(void) { PValue *list=new_value(V_LIST); list->as.list.integerOnly=1; return list; }
PValue *p_map(void) { return new_value(V_MAP); }
PValue *p_function(PFunction fn, PEnv *env, const char *referenceFlags, long paramCount, long copyArgs) { PValue *v=new_value(V_FUNCTION); v->as.function.call=fn; v->as.function.env=env; v->as.function.referenceFlags=referenceFlags; v->as.function.paramCount=paramCount; v->as.function.copyArgs=!!copyArgs; return v; }
PEnv *p_env_new(PEnv *parent) { PEnv *e=(PEnv *)p_alloc(sizeof(PEnv)); e->parent=parent; return e; }
void p_env_reset_iteration(PEnv *env, const char *keepFirst, const char *keepSecond) {
    if (!env) return;
    pthread_mutex_lock(&envMutex);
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
    pthread_mutex_unlock(&envMutex);
}
static Entry *entry_find(Entry *e, const char *key) { for (;e;e=e->next) if (!strcmp(e->key,key)) return e; return NULL; }
static char *copy_cstr(const char *s);
static char *copy_cstr(const char *s) { size_t n=strlen(s); char *r=(char *)p_alloc(n+1); memcpy(r,s,n+1); return r; }
void p_env_define(PEnv *env,const char *name,PValue *value) {
    if (!env) return;
    pthread_mutex_lock(&envMutex);
    Entry *e=entry_find(env->first,name);
    if (e) { if (e->alias) *e->alias=value?value:p_nil(); else e->value=value; pthread_mutex_unlock(&envMutex); return; }
    e=(Entry *)p_alloc(sizeof(Entry)); e->key=copy_cstr(name); e->value=value?value:p_nil(); e->next=env->first; env->first=e;
    pthread_mutex_unlock(&envMutex);
}
PValue *p_env_get(PEnv *env,const char *name) {
    pthread_mutex_lock(&envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { PValue *value=item->alias?*item->alias:item->value; pthread_mutex_unlock(&envMutex); return value; } }
    pthread_mutex_unlock(&envMutex); return p_nil();
}
void p_env_set(PEnv *env,const char *name,PValue *value) {
    pthread_mutex_lock(&envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { if(item->alias)*item->alias=value?value:p_nil();else item->value=value?value:p_nil(); pthread_mutex_unlock(&envMutex); return; } }
    if(env){Entry *item=(Entry *)p_alloc(sizeof(Entry));item->key=copy_cstr(name);item->value=value?value:p_nil();item->next=env->first;env->first=item;}
    pthread_mutex_unlock(&envMutex);
}
static PValue **env_slot(PEnv *env,const char *name) {
    pthread_mutex_lock(&envMutex);
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { PValue **slot=item->alias?item->alias:&item->value; pthread_mutex_unlock(&envMutex); return slot; } }
    pthread_mutex_unlock(&envMutex); return NULL;
}
PValue *p_ref(PEnv *env,const char *name) {
    PValue **slot=env_slot(env,name);
    if(!slot)return p_ref_value(p_nil());
    PValue *ref=new_value(V_REF);ref->as.reference.slot=slot;return ref;
}
PValue *p_ref_value(PValue *value) { PValue **slot=(PValue **)p_alloc(sizeof(PValue *));*slot=value?value:p_nil();PValue *ref=new_value(V_REF);ref->as.reference.slot=slot;return ref; }
PValue *p_ref_slot(PValue **slot) { PValue *ref=new_value(V_REF);ref->as.reference.slot=slot;return ref; }
void p_extension_register(const char *name,PValue *function) {
    pthread_mutex_lock(&extensionMutex);
    for(Extension *e=extensions;e;e=e->next)if(!strcmp(e->name,name)){e->function=function;pthread_mutex_unlock(&extensionMutex);return;}
    Extension *e=(Extension *)p_alloc(sizeof(Extension));e->name=copy_cstr(name);e->function=function;e->next=extensions;extensions=e;
    pthread_mutex_unlock(&extensionMutex);
}
PValue *p_extension_call(PValue *receiverRef,const char *name,long argc,PValue **argv) {
    pthread_mutex_lock(&extensionMutex);PValue *function=NULL;for(Extension *e=extensions;e;e=e->next)if(!strcmp(e->name,name)){function=e->function;break;}pthread_mutex_unlock(&extensionMutex);
    if(!function){fprintf(stderr,"piskra: unknown extension method '%s'\n",name);exit(1);}
    if(!receiverRef||receiverRef->tag!=V_REF){fprintf(stderr,"piskra: extension receiver must be a value\n");exit(1);}
    PValue **slot=receiverRef->as.reference.slot;PValue **args=(PValue **)calloc((size_t)(argc+1),sizeof(PValue *));if(!args)out_of_memory();args[0]=receiverRef;for(long i=0;i<argc;i++)args[i+1]=argv[i];PValue *result=p_call(function,argc+1,args);free(args);return !result||result->tag==V_NIL?*slot:result;
}
void p_env_define_param(PEnv *env,const char *name,PValue *value,long byReference) {
    if(!byReference){p_env_define(env,name,value);return;}
    if(!value||value->tag!=V_REF){fprintf(stderr,"piskra: reference parameter '%s' requires a reference value\n",name);exit(1);}
    pthread_mutex_lock(&envMutex);
    Entry *e=(Entry *)p_alloc(sizeof(Entry));e->key=copy_cstr(name);e->value=p_nil();e->alias=value->as.reference.slot;e->next=env->first;env->first=e;
    pthread_mutex_unlock(&envMutex);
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
static void map_set_value(PValue *m,PValue *key,PValue *value){if(!key||key->tag==V_NIL){fprintf(stderr,"piskra: nil cannot be a map key\n");exit(1);}pthread_mutex_lock(&valueMutex);if(m->as.map.viewEnv){if(key->tag!=V_STRING){pthread_mutex_unlock(&valueMutex);fprintf(stderr,"piskra: globals keys must be strings\n");exit(1);}p_env_set(m->as.map.viewEnv,key->as.string,value);pthread_mutex_unlock(&valueMutex);return;}Entry *e=map_find_value(m,key);if(e){e->value=value?value:p_nil();pthread_mutex_unlock(&valueMutex);return;}e=(Entry *)p_alloc(sizeof(Entry));e->keyValue=key;PValue *keyString=p_to_string(key);e->key=copy_cstr(keyString->as.string);discard_string_conversion(key,keyString);e->value=value?value:p_nil();e->next=NULL;if(m->as.map.last)m->as.map.last->next=e;else m->as.map.first=e;m->as.map.last=e;m->as.map.len++;pthread_mutex_unlock(&valueMutex);}
static void map_set(PValue *m,const char *key,PValue *value){map_set_value(m,p_string(key),value);}
static void list_promote_unlocked(PValue *list) {
    if (!list->as.list.integerOnly) return;
    PValue **items = list->as.list.cap ? (PValue **)p_alloc(list->as.list.cap * sizeof(PValue *)) : NULL;
    for (size_t i = 0; i < list->as.list.len; ++i) items[i] = p_int(list->as.list.intItems[i]);
    p_free(list->as.list.intItems);
    list->as.list.intItems = NULL;
    list->as.list.items = items;
    list->as.list.integerOnly = 0;
}
static void list_reserve_ints_unlocked(PValue *list) {
    if (list->as.list.len < list->as.list.cap) return;
    if (list->as.list.cap > SIZE_MAX / 2 / sizeof(long long)) out_of_memory();
    size_t cap = list->as.list.cap ? list->as.list.cap * 2 : 4;
    long long *items = (long long *)p_alloc(cap * sizeof(long long));
    if (list->as.list.len) memcpy(items, list->as.list.intItems, list->as.list.len * sizeof(long long));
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
    value = value ? value : p_nil();
    if (list->as.list.integerOnly && value->tag == V_INT) {
        list_reserve_ints_unlocked(list);
        list->as.list.intItems[list->as.list.len++] = value->as.integer;
        return;
    }
    list_promote_unlocked(list);
    list_reserve_values_unlocked(list);
    list->as.list.items[list->as.list.len++] = value;
}
void p_list_add(PValue *list,PValue *value){if(!list||list->tag!=V_LIST){fprintf(stderr,"piskra: add expects a list\n");exit(1);}pthread_mutex_lock(&valueMutex);list_add_unlocked(list,value);pthread_mutex_unlock(&valueMutex);}
PValue *p_list_push_int(PValue *list, long long value) {
    if (!list || list->tag != V_LIST) { fprintf(stderr, "piskra: add expects a list\n"); exit(1); }
    pthread_mutex_lock(&valueMutex);
    if (list->as.list.integerOnly) {
        list_reserve_ints_unlocked(list);
        list->as.list.intItems[list->as.list.len++] = value;
    } else {
        list_reserve_values_unlocked(list);
        list->as.list.items[list->as.list.len++] = p_int(value);
    }
    pthread_mutex_unlock(&valueMutex);
    return p_nil();
}
static PValue *list_at(PValue *l,long long i){
    if(!l||l->tag!=V_LIST)return p_nil();
    pthread_mutex_lock(&valueMutex);
    if(i<1||(size_t)i>l->as.list.len){pthread_mutex_unlock(&valueMutex);return p_nil();}
    if(l->as.list.integerOnly){long long value=l->as.list.intItems[i-1];pthread_mutex_unlock(&valueMutex);return p_int(value);}
    PValue *value=l->as.list.items[i-1];pthread_mutex_unlock(&valueMutex);return value;
}
PValue *p_index(PValue *c,PValue *key){if(!c)return p_nil();if(c->tag==V_LIST)return list_at(c,integer(key));if(c->tag==V_MAP){if(c->as.map.viewEnv)return key&&key->tag==V_STRING?p_env_get(c->as.map.viewEnv,key->as.string):p_nil();pthread_mutex_lock(&valueMutex);Entry *e=map_find_value(c,key);PValue *value=e?e->value:p_nil();pthread_mutex_unlock(&valueMutex);return value;}if(c->tag==V_STRING){long long i=integer(key);size_t n=strlen(c->as.string);if(i<1||(size_t)i>n)return p_nil();char b[2]={c->as.string[i-1],0};return p_string(b);}return p_nil();}
PValue *p_index_string(PValue *c,const char *key){
    if(!c)return p_nil();
    if(c->tag==V_MAP){
        if(c->as.map.viewEnv)return p_env_get(c->as.map.viewEnv,key);
        pthread_mutex_lock(&valueMutex);Entry *e=map_find(c,key);PValue *value=e?e->value:p_nil();pthread_mutex_unlock(&valueMutex);return value;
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
        long long i=integer(key);value=value?value:p_nil();pthread_mutex_lock(&valueMutex);
        if(i==(long long)c->as.list.len+1){list_add_unlocked(c,value);pthread_mutex_unlock(&valueMutex);return;}
        if(i<1||(size_t)i>c->as.list.len){pthread_mutex_unlock(&valueMutex);fprintf(stderr,"piskra: list index out of range\n");exit(1);}
        if(c->as.list.integerOnly&&value->tag==V_INT)c->as.list.intItems[i-1]=value->as.integer;
        else{list_promote_unlocked(c);c->as.list.items[i-1]=value;}
        pthread_mutex_unlock(&valueMutex);return;
    }
    fprintf(stderr,"piskra: indexed assignment expects list or map\n");exit(1);
}
PValue *p_field(PValue *c,const char *key){if(!c)return p_nil();if(!strcmp(key,"count")&&(c->tag==V_LIST||c->tag==V_MAP))return p_int((long long)p_count(c));if(c->tag==V_MAP){if(c->as.map.viewEnv)return p_env_get(c->as.map.viewEnv,key);pthread_mutex_lock(&valueMutex);Entry *e=map_find(c,key);PValue *value=e?e->value:p_nil();pthread_mutex_unlock(&valueMutex);return value;}return p_nil();}
void p_field_set(PValue *c,const char *key,PValue *v){if(!c||c->tag!=V_MAP){fprintf(stderr,"piskra: field assignment expects a map\n");exit(1);}if(c->as.map.viewEnv){p_env_set(c->as.map.viewEnv,key,v);return;}map_set(c,key,v);}
static void list_remove_at_unlocked(PValue *l,long long index){
    if(index<1||(size_t)index>l->as.list.len)return;
    size_t at=(size_t)index-1,n=l->as.list.len-1;
    if(l->as.list.integerOnly){
        for(size_t i=at;i<n;i++)l->as.list.intItems[i]=l->as.list.intItems[i+1];
        l->as.list.len=n;
        if(n==0){p_free(l->as.list.intItems);l->as.list.intItems=NULL;l->as.list.cap=0;}
        else if(l->as.list.cap>8&&n<=l->as.list.cap/4){size_t cap=l->as.list.cap/2;if(cap<n)cap=n;long long *items=(long long *)p_alloc(cap*sizeof(long long));memcpy(items,l->as.list.intItems,n*sizeof(long long));p_free(l->as.list.intItems);l->as.list.intItems=items;l->as.list.cap=cap;}
        return;
    }
    for(size_t i=at;i<n;i++)l->as.list.items[i]=l->as.list.items[i+1];
    l->as.list.items[n]=NULL;l->as.list.len=n;
    if(n==0){p_free(l->as.list.items);l->as.list.items=NULL;l->as.list.cap=0;}
    else if(l->as.list.cap>8&&n<=l->as.list.cap/4){size_t cap=l->as.list.cap/2;if(cap<n)cap=n;PValue **items=(PValue **)p_alloc(cap*sizeof(PValue *));memcpy(items,l->as.list.items,n*sizeof(PValue *));p_free(l->as.list.items);l->as.list.items=items;l->as.list.cap=cap;}
}
static void list_remove_at(PValue *l,long long index){pthread_mutex_lock(&valueMutex);list_remove_at_unlocked(l,index);pthread_mutex_unlock(&valueMutex);}
static void map_remove(PValue *m,PValue *key){pthread_mutex_lock(&valueMutex);Entry **p=&m->as.map.first;Entry *prev=NULL;while(*p){Entry *e=*p;if(e->keyValue&&equal(e->keyValue,key)){*p=e->next;if(m->as.map.last==e)m->as.map.last=prev;m->as.map.len--;p_free(e->key);p_free(e);pthread_mutex_unlock(&valueMutex);return;}prev=e;p=&e->next;}pthread_mutex_unlock(&valueMutex);}
PValue *p_method(PValue *r,const char *name,long argc,PValue **argv){
    if(!r){fprintf(stderr,"piskra: method on nil\n");exit(1);}
    if(r->tag==V_LIST){
        if(!strcmp(name,"add")||!strcmp(name,"append")){if(argc)p_list_add(r,argv[0]);return r;}
        if(!strcmp(name,"insert")){if(argc<2)return r;pthread_mutex_lock(&valueMutex);long long i=integer(argv[0]);if(i<1)i=1;if((size_t)i>r->as.list.len+1)i=(long long)r->as.list.len+1;list_add_unlocked(r,NULL);size_t at=(size_t)i-1;for(size_t j=r->as.list.len-1;j>at;j--)r->as.list.items[j]=r->as.list.items[j-1];r->as.list.items[at]=argv[1]?argv[1]:p_nil();pthread_mutex_unlock(&valueMutex);return r;}
        if(!strcmp(name,"removeAt")){if(argc)list_remove_at(r,integer(argv[0]));return r;}
        if(!strcmp(name,"remove")){if(argc){pthread_mutex_lock(&valueMutex);for(size_t i=0;i<r->as.list.len;i++){int match;if(r->as.list.integerOnly){PValue *arg=argv[0];match=arg&&(arg->tag==V_INT||arg->tag==V_FLOAT)&&((double)r->as.list.intItems[i]==number(arg));}else match=equal(r->as.list.items[i],argv[0]);if(match){list_remove_at_unlocked(r,(long long)i+1);break;}}pthread_mutex_unlock(&valueMutex);}return r;}
    }
    if(r->tag==V_MAP&&!strcmp(name,"remove")){if(argc)map_remove(r,argv[0]);return r;}
    fprintf(stderr,"piskra: unknown method '%s'\n",name);exit(1);
}
static Entry *env_visible_entry(PEnv *env,long long index){pthread_mutex_lock(&envMutex);for(PEnv *scope=env;scope;scope=scope->parent)for(Entry *item=scope->first;item;item=item->next){int shadowed=0;for(PEnv *near=env;near!=scope;near=near->parent)if(entry_find(near->first,item->key)){shadowed=1;break;}if(!shadowed){if(index--==0){pthread_mutex_unlock(&envMutex);return item;}}}pthread_mutex_unlock(&envMutex);return NULL;}
static long long env_visible_count(PEnv *env){long long count=0;while(env_visible_entry(env,count))count++;return count;}
long long p_count(PValue *v){if(!v)return 0;if(v->tag==V_LIST){pthread_mutex_lock(&valueMutex);long long n=(long long)v->as.list.len;pthread_mutex_unlock(&valueMutex);return n;}if(v->tag==V_MAP){if(v->as.map.viewEnv)return env_visible_count(v->as.map.viewEnv);pthread_mutex_lock(&valueMutex);long long n=(long long)v->as.map.len;pthread_mutex_unlock(&valueMutex);return n;}if(v->tag==V_STRING)return (long long)strlen(v->as.string);return 0;}
long long p_iter_count(PValue *v){return p_count(v);}
PValue *p_iter_key(PValue *v,long long i){if(!v)return p_nil();if(v->tag==V_LIST)return p_int(i+1);if(v->tag==V_MAP){if(v->as.map.viewEnv){Entry *e=env_visible_entry(v->as.map.viewEnv,i);return e?p_string(e->key):p_nil();}pthread_mutex_lock(&valueMutex);Entry *e=v->as.map.first;for(long long n=0;e&&n<i;n++)e=e->next;PValue *key=e?e->keyValue:p_nil();pthread_mutex_unlock(&valueMutex);return key;}return p_nil();}
PValue *p_iter_value(PValue *v,long long i){if(!v)return p_nil();if(v->tag==V_LIST)return list_at(v,i+1);if(v->tag==V_MAP){if(v->as.map.viewEnv){Entry *e=env_visible_entry(v->as.map.viewEnv,i);return e?p_env_get(v->as.map.viewEnv,e->key):p_nil();}pthread_mutex_lock(&valueMutex);Entry *e=v->as.map.first;for(long long n=0;e&&n<i;n++)e=e->next;PValue *value=e?e->value:p_nil();pthread_mutex_unlock(&valueMutex);return value;}return p_nil();}
void p_env_bind_iter(PEnv *env,PValue *sequence,long long index,const char *first,const char *second,long pair){
    PValue *firstValue=NULL,*secondValue=NULL;
    if(first&&first[0])firstValue=pair?p_iter_key(sequence,index):p_iter_value(sequence,index);
    if(second&&second[0])secondValue=p_iter_value(sequence,index);
    pthread_mutex_lock(&envMutex);
    Entry **link=&env->first;
    while(*link){Entry *item=*link;int keep=(first&&first[0]&&!strcmp(item->key,first))||(second&&second[0]&&!strcmp(item->key,second));if(keep){link=&item->next;continue;}*link=item->next;p_free(item->key);p_free(item);}
    const char *names[2]={first,second};PValue *values[2]={firstValue,secondValue};
    for(int i=0;i<2;i++)if(names[i]&&names[i][0]){Entry *item=entry_find(env->first,names[i]);if(item){if(item->alias)*item->alias=values[i]?values[i]:p_nil();else item->value=values[i]?values[i]:p_nil();}else{item=(Entry *)p_alloc(sizeof(Entry));item->key=copy_cstr(names[i]);item->value=values[i]?values[i]:p_nil();item->next=env->first;env->first=item;}}
    pthread_mutex_unlock(&envMutex);
}
PValue *p_iter_unpack(PValue *v,long long i,long long target){if(!v)return p_nil();if(v->tag==V_MAP)return target==0?p_iter_key(v,i):target==1?p_iter_value(v,i):p_nil();if(v->tag==V_LIST){PValue *item=p_iter_value(v,i);return p_index(item,p_int(target+1));}return p_nil();}
PValue *p_print_values(long argc,PValue **argv){pthread_mutex_lock(&printMutex);for(int i=0;i<argc;i++){ if(i)fputc('\t',stdout);PValue *v=argv[i];if(!v||v->tag==V_NIL)fputs("nil",stdout);else if(v->tag==V_STRING)fputs(v->as.string,stdout);else if(v->tag==V_INT)printf("%lld",v->as.integer);else if(v->tag==V_FLOAT)printf("%.15g",v->as.real);else if(v->tag==V_BOOL)fputs(v->as.boolean?"true":"false",stdout);else if(v->tag==V_LIST)fputs("<list>",stdout);else if(v->tag==V_MAP)fputs("<map>",stdout);else if(v->tag==V_TASK)fputs("<task>",stdout);else fputs("<function>",stdout);}fputc('\n',stdout);fflush(stdout);pthread_mutex_unlock(&printMutex);return p_nil();}
PValue *p_nil_value(void){return p_nil();}
PValue *p_arg(PValue **argv,long index,long argc){return argv&&index>=0&&index<argc?argv[index]:p_nil();}
typedef struct { PValue **from; PValue **to; size_t len,cap; } CloneMemo;
static PValue *clone_value(PValue *value,CloneMemo *memo){if(!value||value->tag==V_NIL)return p_nil();if(value->tag==V_FUNCTION||value->tag==V_TASK)return value;for(size_t i=0;i<memo->len;i++)if(memo->from[i]==value)return memo->to[i];PValue *copy=NULL;switch(value->tag){case V_INT:copy=p_int(value->as.integer);break;case V_FLOAT:copy=p_float(value->as.real);break;case V_BOOL:copy=p_bool(value->as.boolean);break;case V_STRING:copy=p_string(value->as.string);break;case V_LIST:copy=p_list();break;case V_MAP:copy=p_map();break;default:return value;}if(memo->len==memo->cap){size_t cap=memo->cap?memo->cap*2:16;PValue **from=(PValue **)realloc(memo->from,cap*sizeof(PValue *));PValue **to=(PValue **)realloc(memo->to,cap*sizeof(PValue *));if(!from||!to)out_of_memory();memo->from=from;memo->to=to;memo->cap=cap;}memo->from[memo->len]=value;memo->to[memo->len++]=copy;if(value->tag==V_LIST){long long len=p_count(value);for(long long i=1;i<=len;i++)p_list_add(copy,clone_value(list_at(value,i),memo));}else if(value->tag==V_MAP){long long count=p_count(value);for(long long i=0;i<count;i++){PValue *sourceKey=p_iter_key(value,i);PValue *key=clone_value(sourceKey,memo);if(value->as.map.viewEnv&&sourceKey&&sourceKey->tag==V_STRING){p_free(sourceKey->as.string);p_free(sourceKey);}PValue *item=clone_value(p_iter_value(value,i),memo);map_set_value(copy,key,item);}}return copy;}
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
    pthread_mutex_lock(&taskMutex);
    if(shuttingDown){pthread_mutex_unlock(&taskMutex);p_free(handle);free(args);pthread_cond_destroy(&task->completed);pthread_mutex_destroy(&task->mutex);free(task);fprintf(stderr,"piskra: cannot spawn while shutting down\n");exit(1);}
    int status=pthread_create(&task->thread,NULL,task_worker,task);
    if(status==0){task->next=tasks;tasks=task;}
    pthread_mutex_unlock(&taskMutex);
    if(status!=0){p_free(handle);free(args);pthread_cond_destroy(&task->completed);pthread_mutex_destroy(&task->mutex);free(task);fprintf(stderr,"piskra: failed to create native task (%d)\n",status);exit(1);}
    return handle;
}
PValue *p_await(PValue *value) {
    if(!value||value->tag!=V_TASK){fprintf(stderr,"piskra: await expects a task\n");exit(1);}
    PTask *task=value->as.task;
    join_task(task);
    return task->result?task->result:p_nil();
}
PValue *p_call(PValue *fn,long argc,PValue **argv){if(!fn||fn->tag!=V_FUNCTION||!fn->as.function.call){fprintf(stderr,"piskra: attempt to call a non-function\n");exit(1);}if(argc<0){fprintf(stderr,"piskra: invalid argument count\n");exit(1);}PValue **actual=argc?(PValue **)calloc((size_t)argc,sizeof(PValue *)):NULL;if(argc&&!actual)out_of_memory();CloneMemo memo={0};for(long i=0;i<argc;i++){PValue *arg=argv?argv[i]:p_nil();int byReference=i<fn->as.function.paramCount&&fn->as.function.referenceFlags&&fn->as.function.referenceFlags[i]=='1';if(byReference){if(!arg||arg->tag!=V_REF){fprintf(stderr,"piskra: reference parameter %ld requires a variable argument\n",i+1);exit(1);}actual[i]=arg;}else{PValue *source=arg&&arg->tag==V_REF?*arg->as.reference.slot:arg;actual[i]=fn->as.function.copyArgs?clone_value(source,&memo):source;if(arg&&arg->tag==V_REF)p_free(arg);}}PValue *result=fn->as.function.call(fn->as.function.env,argc,actual);for(long i=0;i<argc;i++)if(actual[i]&&actual[i]->tag==V_REF)p_free(actual[i]);free(actual);free(memo.from);free(memo.to);return result;}
static PValue *bi_range(PEnv *e,long n,PValue **a){(void)e;if(n<1||n>3){fprintf(stderr,"piskra: range expects one to three arguments\n");exit(1);}long long start=0,end=integer(a[0]),step=1;if(n>=2){start=end;end=integer(a[1]);}if(n==3)step=integer(a[2]);if(step==0){fprintf(stderr,"piskra: range step cannot be zero\n");exit(1);}PValue *items=p_list();for(long long value=start;step>0?value<end:value>end;){p_list_add(items,p_int(value));if((step>0&&value>LLONG_MAX-step)||(step<0&&value<LLONG_MIN-step))break;value+=step;}return items;}
static PValue *bi_print(PEnv *e,long n,PValue **a){(void)e;return p_print_values(n,a);}
static PValue *bi_len(PEnv *e,long n,PValue **a){(void)e;return p_int(n?p_count(a[0]):0);}
static PValue *bi_str(PEnv *e,long n,PValue **a){(void)e;return n?p_to_string(a[0]):p_string("");}
static PValue *bi_int(PEnv *e,long n,PValue **a){(void)e;return p_int(n?integer(a[0]):0);}
static PValue *bi_float(PEnv *e,long n,PValue **a){(void)e;return p_float(n?number(a[0]):0);}
static PValue *bi_push(PEnv *e,long n,PValue **a){(void)e;if(n>1){PValue *list=a[0]&&a[0]->tag==V_REF?*a[0]->as.reference.slot:a[0];p_list_add(list,a[1]);}return p_nil();}
static PValue *bi_pop(PEnv *e,long n,PValue **a){
    (void)e;PValue *list=n&&a[0]&&a[0]->tag==V_REF?*a[0]->as.reference.slot:(n?a[0]:NULL);
    if(!list||list->tag!=V_LIST)return p_nil();
    pthread_mutex_lock(&valueMutex);
    if(!list->as.list.len){pthread_mutex_unlock(&valueMutex);return p_nil();}
    size_t last=list->as.list.len;PValue *v;
    if(list->as.list.integerOnly)v=p_int(list->as.list.intItems[last-1]);else v=list->as.list.items[last-1];
    list_remove_at_unlocked(list,(long long)last);pthread_mutex_unlock(&valueMutex);return v;
}
static PValue *bi_type(PEnv *e,long n,PValue **a){(void)e;if(!n)return p_string("nil");switch(a[0]->tag){case V_NIL:return p_string("nil");case V_INT:case V_FLOAT:return p_string("number");case V_BOOL:return p_string("boolean");case V_STRING:return p_string("string");case V_LIST:return p_string("list");case V_MAP:return p_string("map");case V_FUNCTION:return p_string("function");case V_TASK:return p_string("task");default:return p_string("nil");}}
static PValue *bi_globals(PEnv *e,long n,PValue **a){(void)n;(void)a;return p_globals(e);}
void p_install_builtins(PEnv *env){p_env_define(env,"range",p_function(bi_range,env,"",0,1));p_env_define(env,"print",p_function(bi_print,env,"",0,1));p_env_define(env,"puts",p_function(bi_print,env,"",0,1));p_env_define(env,"len",p_function(bi_len,env,"",0,1));p_env_define(env,"str",p_function(bi_str,env,"",0,1));p_env_define(env,"int",p_function(bi_int,env,"",0,1));p_env_define(env,"float",p_function(bi_float,env,"",0,1));p_env_define(env,"push",p_function(bi_push,env,"10",2,1));p_env_define(env,"pop",p_function(bi_pop,env,"1",1,1));p_env_define(env,"type",p_function(bi_type,env,"",0,1));p_env_define(env,"globals",p_function(bi_globals,env,"",0,1));}
