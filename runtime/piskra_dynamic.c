#include "piskra_dynamic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

typedef enum { V_NIL, V_INT, V_FLOAT, V_BOOL, V_STRING, V_LIST, V_MAP, V_FUNCTION } VTag;
typedef struct AllocNode { void *ptr; struct AllocNode *next; } AllocNode;
typedef struct Entry { char *key; PValue *keyValue; PValue *value; struct Entry *next; } Entry;
struct PValue {
    VTag tag;
    union {
        long long integer;
        double real;
        int boolean;
        char *string;
        struct { PValue **items; size_t len; size_t cap; } list;
        struct { Entry *first; size_t len; } map;
        struct { PFunction call; PEnv *env; } function;
    } as;
};
struct PEnv { PEnv *parent; Entry *first; };
static AllocNode *allocs;
static PValue nilSingleton = { .tag = V_NIL };

static void *p_alloc(size_t size) {
    void *p = calloc(1, size ? size : 1);
    AllocNode *n = (AllocNode *)malloc(sizeof(AllocNode));
    if (!p || !n) { fprintf(stderr, "piskra: out of memory\n"); exit(1); }
    n->ptr = p; n->next = allocs; allocs = n;
    return p;
}
void p_shutdown(void) {
    AllocNode *n = allocs;
    while (n) { AllocNode *next = n->next; free(n->ptr); free(n); n = next; }
    allocs = NULL;
}
void p_init(void) { atexit(p_shutdown); }
static PValue *new_value(VTag tag) { PValue *v=(PValue *)p_alloc(sizeof(PValue)); v->tag=tag; return v; }
PValue *p_nil(void) { return &nilSingleton; }
PValue *p_int(long long n) { PValue *v=new_value(V_INT); v->as.integer=n; return v; }
PValue *p_float(double n) { PValue *v=new_value(V_FLOAT); v->as.real=n; return v; }
PValue *p_bool(long b) { PValue *v=new_value(V_BOOL); v->as.boolean=!!b; return v; }
PValue *p_string(const char *s) { PValue *v=new_value(V_STRING); size_t n=strlen(s); v->as.string=(char *)p_alloc(n+1); memcpy(v->as.string,s,n+1); return v; }
PValue *p_list(void) { return new_value(V_LIST); }
PValue *p_map(void) { return new_value(V_MAP); }
PValue *p_function(PFunction fn, PEnv *env) { PValue *v=new_value(V_FUNCTION); v->as.function.call=fn; v->as.function.env=env; return v; }
PEnv *p_env_new(PEnv *parent) { PEnv *e=(PEnv *)p_alloc(sizeof(PEnv)); e->parent=parent; return e; }
static Entry *entry_find(Entry *e, const char *key) { for (;e;e=e->next) if (!strcmp(e->key,key)) return e; return NULL; }
static char *copy_cstr(const char *s) { size_t n=strlen(s); char *r=(char *)p_alloc(n+1); memcpy(r,s,n+1); return r; }
void p_env_define(PEnv *env,const char *name,PValue *value) {
    if (!env) return;
    Entry *e=entry_find(env->first,name);
    if (e) { e->value=value; return; }
    e=(Entry *)p_alloc(sizeof(Entry)); e->key=copy_cstr(name); e->value=value?value:p_nil(); e->next=env->first; env->first=e;
}
PValue *p_env_get(PEnv *env,const char *name) {
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) return item->value; }
    return p_nil();
}
void p_env_set(PEnv *env,const char *name,PValue *value) {
    for (PEnv *e=env;e;e=e->parent) { Entry *item=entry_find(e->first,name); if(item) { item->value=value?value:p_nil(); return; } }
    p_env_define(env,name,value);
}
static double number(PValue *v) { if(!v)return 0; if(v->tag==V_FLOAT)return v->as.real; if(v->tag==V_INT)return (double)v->as.integer; if(v->tag==V_BOOL)return v->as.boolean; if(v->tag==V_STRING)return strtod(v->as.string,NULL); return 0; }
static long long integer(PValue *v) { return (long long)number(v); }
long long p_as_int(PValue *v) { return integer(v); }
long p_truthy(PValue *v) {
    if(!v||v->tag==V_NIL)return 0;
    switch(v->tag){case V_BOOL:return v->as.boolean;case V_INT:return v->as.integer!=0;case V_FLOAT:return v->as.real!=0.0;case V_STRING:return v->as.string[0]!=0;default:return 1;}
}
PValue *p_to_string(PValue *v) {
    if(!v||v->tag==V_NIL)return p_string("nil");
    char buf[128];
    switch(v->tag){case V_STRING:return v;case V_INT:snprintf(buf,sizeof buf,"%lld",v->as.integer);return p_string(buf);case V_FLOAT:snprintf(buf,sizeof buf,"%.15g",v->as.real);return p_string(buf);case V_BOOL:return p_string(v->as.boolean?"true":"false");case V_LIST:return p_string("<list>");case V_MAP:return p_string("<map>");case V_FUNCTION:return p_string("<function>");default:return p_string("nil");}
}
static const char *str(PValue *v) { PValue *s=p_to_string(v); return s->as.string; }
PValue *p_concat(PValue *a,PValue *b) { const char *x=str(a),*y=str(b); size_t nx=strlen(x),ny=strlen(y); char *buf=(char *)p_alloc(nx+ny+1); memcpy(buf,x,nx);memcpy(buf+nx,y,ny+1);return p_string(buf); }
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
static void map_set_value(PValue *m,PValue *key,PValue *value){if(!key||key->tag==V_NIL){fprintf(stderr,"piskra: nil cannot be a map key\n");exit(1);}Entry *e=map_find_value(m,key);if(e){e->value=value?value:p_nil();return;}e=(Entry *)p_alloc(sizeof(Entry));e->keyValue=key;e->key=copy_cstr(str(key));e->value=value?value:p_nil();e->next=NULL;if(!m->as.map.first)m->as.map.first=e;else{Entry *tail=m->as.map.first;while(tail->next)tail=tail->next;tail->next=e;}m->as.map.len++;}
static void map_set(PValue *m,const char *key,PValue *value){map_set_value(m,p_string(key),value);}
void p_list_add(PValue *list,PValue *value){if(!list||list->tag!=V_LIST){fprintf(stderr,"piskra: add expects a list\n");exit(1);}if(list->as.list.len==list->as.list.cap){size_t cap=list->as.list.cap?list->as.list.cap*2:4;PValue **items=(PValue **)p_alloc(cap*sizeof(PValue *));if(list->as.list.len)memcpy(items,list->as.list.items,list->as.list.len*sizeof(PValue *));list->as.list.items=items;list->as.list.cap=cap;}list->as.list.items[list->as.list.len++]=value?value:p_nil();}
static PValue *list_at(PValue *l,long long i){if(!l||l->tag!=V_LIST)return p_nil();if(i<1||(size_t)i>l->as.list.len)return p_nil();return l->as.list.items[i-1];}
PValue *p_index(PValue *c,PValue *key){if(!c)return p_nil();if(c->tag==V_LIST)return list_at(c,integer(key));if(c->tag==V_MAP){Entry *e=map_find_value(c,key);return e?e->value:p_nil();}if(c->tag==V_STRING){long long i=integer(key);size_t n=strlen(c->as.string);if(i<1||(size_t)i>n)return p_nil();char b[2]={c->as.string[i-1],0};return p_string(b);}return p_nil();}
void p_index_set(PValue *c,PValue *key,PValue *value){if(!c)return;if(c->tag==V_MAP){map_set_value(c,key,value);return;}if(c->tag==V_LIST){long long i=integer(key);if(i==(long long)c->as.list.len+1){p_list_add(c,value);return;}if(i<1||(size_t)i>c->as.list.len){fprintf(stderr,"piskra: list index out of range\n");exit(1);}c->as.list.items[i-1]=value;return;}fprintf(stderr,"piskra: indexed assignment expects list or map\n");exit(1);}
PValue *p_field(PValue *c,const char *key){if(!c)return p_nil();if(!strcmp(key,"count")&&(c->tag==V_LIST||c->tag==V_MAP))return p_int((long long)p_count(c));if(c->tag==V_MAP){Entry *e=map_find(c,key);return e?e->value:p_nil();}return p_nil();}
void p_field_set(PValue *c,const char *key,PValue *v){if(!c||c->tag!=V_MAP){fprintf(stderr,"piskra: field assignment expects a map\n");exit(1);}map_set(c,key,v);}
static void list_remove_at(PValue *l,long long index){if(index<1||(size_t)index>l->as.list.len)return;size_t n=l->as.list.len-1;PValue **items=n?(PValue **)p_alloc(n*sizeof(PValue *)):NULL;size_t j=0;for(size_t i=0;i<l->as.list.len;i++)if(i!=(size_t)(index-1))items[j++]=l->as.list.items[i];l->as.list.items=items;l->as.list.len=n;l->as.list.cap=n;}
static void map_remove(PValue *m,PValue *key){Entry **p=&m->as.map.first;while(*p){if((*p)->keyValue&&equal((*p)->keyValue,key)){*p=(*p)->next;m->as.map.len--;return;}p=&(*p)->next;}}
PValue *p_method(PValue *r,const char *name,long argc,PValue **argv){
    if(!r){fprintf(stderr,"piskra: method on nil\n");exit(1);}
    if(r->tag==V_LIST){
        if(!strcmp(name,"add")||!strcmp(name,"append")){if(argc)p_list_add(r,argv[0]);return r;}
        if(!strcmp(name,"insert")){if(argc<2)return r;long long i=integer(argv[0]);if(i<1)i=1;if((size_t)i>r->as.list.len+1)i=(long long)r->as.list.len+1;size_t n=r->as.list.len+1;PValue **items=(PValue **)p_alloc(n*sizeof(PValue *));for(size_t j=0;j<(size_t)i-1;j++)items[j]=r->as.list.items[j];items[i-1]=argv[1];for(size_t j=(size_t)i;j<n;j++)items[j]=r->as.list.items[j-1];r->as.list.items=items;r->as.list.len=n;r->as.list.cap=n;return r;}
        if(!strcmp(name,"removeAt")){if(argc)list_remove_at(r,integer(argv[0]));return r;}
        if(!strcmp(name,"remove")){if(argc)for(size_t i=0;i<r->as.list.len;i++)if(equal(r->as.list.items[i],argv[0])){list_remove_at(r,(long long)i+1);break;}return r;}
    }
    if(r->tag==V_MAP&&!strcmp(name,"remove")){if(argc)map_remove(r,argv[0]);return r;}
    fprintf(stderr,"piskra: unknown method '%s'\n",name);exit(1);
}
long long p_count(PValue *v){if(!v)return 0;if(v->tag==V_LIST)return (long long)v->as.list.len;if(v->tag==V_MAP)return (long long)v->as.map.len;if(v->tag==V_STRING)return (long long)strlen(v->as.string);return 0;}
long long p_iter_count(PValue *v){return p_count(v);}
PValue *p_iter_key(PValue *v,long long i){if(!v)return p_nil();if(v->tag==V_LIST)return p_int(i+1);if(v->tag==V_MAP){Entry *e=v->as.map.first;for(long long n=0;e&&n<i;n++)e=e->next;return e?e->keyValue:p_nil();}return p_nil();}
PValue *p_iter_value(PValue *v,long long i){if(!v)return p_nil();if(v->tag==V_LIST)return list_at(v,i+1);if(v->tag==V_MAP){Entry *e=v->as.map.first;for(long long n=0;e&&n<i;n++)e=e->next;return e?e->value:p_nil();}return p_nil();}
PValue *p_print_values(long argc,PValue **argv){for(int i=0;i<argc;i++){if(i)fputc('\t',stdout);PValue *v=argv[i];if(!v||v->tag==V_NIL)fputs("nil",stdout);else if(v->tag==V_STRING)fputs(v->as.string,stdout);else if(v->tag==V_INT)printf("%lld",v->as.integer);else if(v->tag==V_FLOAT)printf("%.15g",v->as.real);else if(v->tag==V_BOOL)fputs(v->as.boolean?"true":"false",stdout);else if(v->tag==V_LIST)fputs("<list>",stdout);else if(v->tag==V_MAP)fputs("<map>",stdout);else fputs("<function>",stdout);}fputc('\n',stdout);fflush(stdout);return p_nil();}
PValue *p_nil_value(void){return p_nil();}
PValue *p_arg(PValue **argv,long index,long argc){return argv&&index>=0&&index<argc?argv[index]:p_nil();}
PValue *p_call(PValue *fn,long argc,PValue **argv){if(!fn||fn->tag!=V_FUNCTION||!fn->as.function.call){fprintf(stderr,"piskra: attempt to call a non-function\n");exit(1);}return fn->as.function.call(fn->as.function.env,argc,argv);}
static PValue *bi_print(PEnv *e,long n,PValue **a){(void)e;return p_print_values(n,a);}
static PValue *bi_len(PEnv *e,long n,PValue **a){(void)e;return p_int(n?p_count(a[0]):0);}
static PValue *bi_str(PEnv *e,long n,PValue **a){(void)e;return n?p_to_string(a[0]):p_string("");}
static PValue *bi_int(PEnv *e,long n,PValue **a){(void)e;return p_int(n?integer(a[0]):0);}
static PValue *bi_float(PEnv *e,long n,PValue **a){(void)e;return p_float(n?number(a[0]):0);}
static PValue *bi_push(PEnv *e,long n,PValue **a){(void)e;if(n>1)p_list_add(a[0],a[1]);return p_nil();}
static PValue *bi_pop(PEnv *e,long n,PValue **a){(void)e;if(!n||!a[0]||a[0]->tag!=V_LIST||!a[0]->as.list.len)return p_nil();PValue *v=a[0]->as.list.items[a[0]->as.list.len-1];list_remove_at(a[0],(long long)a[0]->as.list.len);return v;}
static PValue *bi_type(PEnv *e,long n,PValue **a){(void)e;if(!n)return p_string("nil");switch(a[0]->tag){case V_NIL:return p_string("nil");case V_INT:case V_FLOAT:return p_string("number");case V_BOOL:return p_string("boolean");case V_STRING:return p_string("string");case V_LIST:return p_string("list");case V_MAP:return p_string("map");case V_FUNCTION:return p_string("function");default:return p_string("nil");}}
void p_install_builtins(PEnv *env){p_env_define(env,"print",p_function(bi_print,env));p_env_define(env,"puts",p_function(bi_print,env));p_env_define(env,"len",p_function(bi_len,env));p_env_define(env,"str",p_function(bi_str,env));p_env_define(env,"int",p_function(bi_int,env));p_env_define(env,"float",p_function(bi_float,env));p_env_define(env,"push",p_function(bi_push,env));p_env_define(env,"pop",p_function(bi_pop,env));p_env_define(env,"type",p_function(bi_type,env));}
