// requests: safe, buffered HTTP client backed by the host libcurl runtime,
// extended with a low-level, dependency-free HTTP/1.1 engine (http_lib).
#include "piskra_dynamic.h"
#include "raw_internal.h"
#include "http_lib.h"
#include "vendor/yyjson/yyjson.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {
using rawi::deref;
struct CURL;
struct curl_slist { char *data; curl_slist *next; };
using CurlGlobalInit = int (*)(long);
using CurlEasyInit = CURL *(*)();
using CurlEasyCleanup = void (*)(CURL *);
using CurlEasyReset = void (*)(CURL *);
using CurlEasySetopt = int (*)(CURL *, int, ...);
using CurlEasyPerform = int (*)(CURL *);
using CurlEasyGetinfo = int (*)(CURL *, int, ...);
using CurlEasyStrerror = const char *(*)(int);
using CurlSlistAppend = curl_slist *(*)(curl_slist *, const char *);
using CurlSlistFree = void (*)(curl_slist *);
struct CurlApi {
    void *lib = nullptr;
    CurlGlobalInit globalInit = nullptr;
    CurlEasyInit init = nullptr; CurlEasyCleanup cleanup = nullptr; CurlEasyReset reset = nullptr;
    CurlEasySetopt setopt = nullptr; CurlEasyPerform perform = nullptr; CurlEasyGetinfo getinfo = nullptr;
    CurlEasyStrerror strerror = nullptr; CurlSlistAppend slistAppend = nullptr; CurlSlistFree slistFree = nullptr;
    bool ready = false;
    template<class T> T sym(const char *name) {
#if defined(_WIN32)
        return reinterpret_cast<T>(GetProcAddress((HMODULE)lib, name));
#else
        return reinterpret_cast<T>(dlsym(lib, name));
#endif
    }
    bool load() {
        if (ready) return true;
        if (!lib) {
#if defined(_WIN32)
            const char *names[] = {"libcurl.dll", "libcurl-x64.dll", "curl.dll", nullptr};
            for (auto p=names; *p && !lib; ++p) lib = LoadLibraryA(*p);
#elif defined(__APPLE__)
            const char *names[] = {"libcurl.4.dylib", "libcurl.dylib", "/usr/lib/libcurl.4.dylib", nullptr};
            for (auto p=names; *p && !lib; ++p) lib = dlopen(*p, RTLD_NOW | RTLD_LOCAL);
#else
            const char *names[] = {"libcurl.so.4", "libcurl.so", nullptr};
            for (auto p=names; *p && !lib; ++p) lib = dlopen(*p, RTLD_NOW | RTLD_LOCAL);
#endif
        }
        if (!lib) return false;
        globalInit=sym<CurlGlobalInit>("curl_global_init");
        init=sym<CurlEasyInit>("curl_easy_init"); cleanup=sym<CurlEasyCleanup>("curl_easy_cleanup");
        reset=sym<CurlEasyReset>("curl_easy_reset"); setopt=sym<CurlEasySetopt>("curl_easy_setopt");
        perform=sym<CurlEasyPerform>("curl_easy_perform"); getinfo=sym<CurlEasyGetinfo>("curl_easy_getinfo");
        strerror=sym<CurlEasyStrerror>("curl_easy_strerror"); slistAppend=sym<CurlSlistAppend>("curl_slist_append");
        slistFree=sym<CurlSlistFree>("curl_slist_free_all");
        ready=globalInit&&init&&cleanup&&reset&&setopt&&perform&&getinfo&&strerror&&slistAppend&&slistFree;
        if(ready && globalInit(3L)!=0) ready=false;
        return ready;
    }
};
CurlApi g_curl;
std::mutex g_apiMutex;
bool curlAvailable() { std::lock_guard<std::mutex> lock(g_apiMutex); return g_curl.load(); }

// Numeric CURLOPT/CURLINFO values are part of libcurl's stable public ABI.
constexpr int O_WRITEDATA=10001, O_URL=10002, O_PROXY=10004, O_USERPWD=10005,
 O_ERRORBUFFER=10010, O_POSTFIELDS=10015, O_USERAGENT=10018, O_HTTPHEADER=10023,
 O_COOKIE=10022, O_HEADERDATA=10029, O_COOKIEFILE=10031, O_CUSTOMREQUEST=10036,
 O_FOLLOWLOCATION=52, O_MAXREDIRS=68, O_NOBODY=44, O_FAILONERROR=45, O_UPLOAD=46,
 O_TIMEOUT=13, O_CONNECTTIMEOUT=78, O_HTTPGET=80, O_SSL_VERIFYPEER=64,
 O_SSL_VERIFYHOST=81, O_NOSIGNAL=99, O_TIMEOUT_MS=155, O_CONNECTTIMEOUT_MS=156,
 O_WRITEFUNCTION=20011, O_HEADERFUNCTION=20079, O_ACCEPT_ENCODING=10102,
 O_POSTFIELDSIZE_LARGE=30120;
constexpr int I_EFFECTIVE_URL=0x100001, I_RESPONSE_CODE=0x200002, I_TOTAL_TIME=0x300003,
 I_SIZE_DOWNLOAD=0x300008;
constexpr int CURLE_OK=0;

[[noreturn]] void fail(const std::string &s) { rawi::fail(P_ERR_IO, s.c_str()); }
PValue *get(PValue *map, const char *key) { map=deref(map); if(!map||tagof(map) != V_MAP)return nullptr;PValue*v=deref(p_map_get_string_unlocked(map,key));return v&&tagof(v) != V_NIL?v:nullptr; }
PValue *getEither(PValue *primary,PValue *defaults,const char *key) { PValue *v=get(primary,key); return v?v:get(defaults,key); }
bool truth(PValue *v, bool fallback) {
    v=deref(v); if(!v) return fallback;
    if(tagof(v) == V_BOOL) return v->as.boolean!=0;
    if(p_is_int(v)) return p_as_int(v)!=0;
    return fallback;
}
bool stringValue(PValue *v, std::string &s) {
    v=deref(v); if(!v||tagof(v) != V_STRING) return false;
    s.assign(v->as.string.data,(size_t)v->as.string.len); return true;
}
std::string valueString(PValue *v) {
    v=deref(v); if(!v||tagof(v) == V_NIL) return "";
    if(tagof(v) == V_STRING) return std::string(v->as.string.data,(size_t)v->as.string.len);
    PValue *s=p_to_string(v); s=deref(s);
    if(s&&tagof(s) == V_STRING) return std::string(s->as.string.data,(size_t)s->as.string.len);
    return "";
}
long long intOption(PValue *opts,const char *name,long long fallback) {
    PValue *v=get(opts,name); if(!v) return fallback;
    if(p_is_int(v)) return p_as_int(v);
    if(tagof(v) == V_FLOAT && std::isfinite(v->as.real)) return (long long)v->as.real;
    return fallback;
}
std::string lower(std::string s) { for(char &c:s)c=(char)std::tolower((unsigned char)c); return s; }
std::string trim(std::string s) {
    size_t a=0,b=s.size(); while(a<b&&(s[a]==' '||s[a]=='\t'||s[a]=='\r'||s[a]=='\n'))a++;
    while(b>a&&(s[b-1]==' '||s[b-1]=='\t'||s[b-1]=='\r'||s[b-1]=='\n'))b--;
    return s.substr(a,b-a);
}
std::string percentEncode(const std::string &s) {
    static const char hex[]="0123456789ABCDEF"; std::string out; out.reserve(s.size()+8);
    for(unsigned char c:s) {
        if((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'||c=='~') out.push_back((char)c);
        else { out.push_back('%'); out.push_back(hex[c>>4]); out.push_back(hex[c&15]); }
    } return out;
}
std::string originOf(const std::string &u) {
    std::string scheme, host, path; int port;
    if (!piskra_http::parseUrl(u, scheme, host, port, path)) return {};
    return scheme + "://" + host + ":" + std::to_string(port);
}
bool safeUrl(const std::string &u) {
    std::string scheme, host, path; int port; return piskra_http::parseUrl(u, scheme, host, port, path);
}
bool headerToken(const std::string &s) {
    if(s.empty())return false;
    for(unsigned char c:s) {
        bool alphaNum=(c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9');
        if(!(alphaNum||c==33||c==35||c==36||c==37||c==38||c==39||c==42||c==43||c==45||c==46||c==94||c==95||c==96||c==124||c==126))return false;
    }
    return true;
}
bool safeHeaderValue(const std::string &s) { return s.find('\r')==std::string::npos&&s.find('\n')==std::string::npos&&s.find('\0')==std::string::npos; }

struct Transfer {
    std::string body;
    size_t headerBytes=0;
    bool headersTooLarge=false;
    std::map<std::string,std::string> headers;
    std::map<std::string,std::vector<std::string>> values;
    size_t cap=16*1024*1024;
    bool tooLarge=false;
    std::string statusText;
};
size_t bodyCallback(char *ptr,size_t size,size_t nmemb,void *userdata) {
    Transfer *t=(Transfer*)userdata; if(size&&nmemb>SIZE_MAX/size)return 0; size_t n=size*nmemb;
    if(n>t->cap-t->body.size()) { t->tooLarge=true; return 0; }
    t->body.append(ptr,n); return n;
}
size_t headerCallback(char *ptr,size_t size,size_t nmemb,void *userdata) {
    Transfer *t=(Transfer*)userdata; if(size&&nmemb>SIZE_MAX/size)return 0; size_t n=size*nmemb;
    if(n>65536-t->headerBytes){t->headersTooLarge=true;return 0;}t->headerBytes+=n;
    std::string line(ptr,n);
    if(line.rfind("HTTP/",0)==0) {
        t->headers.clear(); t->values.clear(); t->statusText.clear();
        size_t version=line.find(' '), code=version==std::string::npos?version:line.find_first_not_of(' ',version);
        size_t reason=code==std::string::npos?code:line.find(' ',code);
        if(reason!=std::string::npos) t->statusText=trim(line.substr(reason+1));
        return n;
    }
    size_t colon=line.find(':'); if(colon!=std::string::npos) {
        std::string k=lower(trim(line.substr(0,colon))), v=trim(line.substr(colon+1));
        t->values[k].push_back(v); t->headers[k]=v;
    }
    return n;
}
void addHeader(PValue *out,const std::string &key,const std::string &value) {
    p_index_set_string(out,key.c_str(),p_string_len(value.data(),(int64_t)value.size()));
}
bool validUtf8(const std::string &s) {
    for(size_t i=0;i<s.size();) {
        unsigned char c=(unsigned char)s[i++]; if(c<0x80)continue;
        if(c>=0xC2&&c<=0xDF){if(i>=s.size()||((unsigned char)s[i++]&0xC0)!=0x80)return false;continue;}
        if(c>=0xE0&&c<=0xEF){if(i+1>=s.size())return false;unsigned char a=(unsigned char)s[i++],b=(unsigned char)s[i++];if((b&0xC0)!=0x80)return false;if(c==0xE0){if(a<0xA0||a>0xBF)return false;}else if(c==0xED){if(a<0x80||a>0x9F)return false;}else if((a&0xC0)!=0x80)return false;continue;}
        if(c>=0xF0&&c<=0xF4){if(i+2>=s.size())return false;unsigned char a=(unsigned char)s[i++],b=(unsigned char)s[i++],d=(unsigned char)s[i++];if((b&0xC0)!=0x80||(d&0xC0)!=0x80)return false;if(c==0xF0){if(a<0x90||a>0xBF)return false;}else if(c==0xF4){if(a<0x80||a>0x8F)return false;}else if((a&0xC0)!=0x80)return false;continue;}
        return false;
    }
    return true;
}
std::string jsonEncode(PValue *v,int depth,std::unordered_map<PValue*,bool>& active) {
    if(depth>256) fail("requests: JSON body nesting too deep");
    v=deref(v); if(!v||tagof(v) == V_NIL)return "null";
    switch (tagof(v)) {
        case V_BOOL:return v->as.boolean?"true":"false";
        case V_INT:return std::to_string(p_as_int(v));
        case V_FLOAT: {
            if(!std::isfinite(v->as.real))return "null";
            char b[64]; std::snprintf(b,sizeof b,"%.17g",v->as.real); return b;
        }
        case V_STRING: {
            std::string in(v->as.string.data,(size_t)v->as.string.len), out="\"";
            if(!validUtf8(in))fail("requests: JSON body strings must be valid UTF-8");
            for(unsigned char c:in) { switch(c) { case '"':out+="\\\"";break; case '\\':out+="\\\\";break; case '\n':out+="\\n";break; case '\r':out+="\\r";break; case '\t':out+="\\t";break; case '\b':out+="\\b";break; case '\f':out+="\\f";break; default: if(c<32){char b[7];std::snprintf(b,sizeof b,"\\u%04x",c);out+=b;}else out.push_back((char)c); } }
            return out+"\"";
        }
        case V_LIST: {
            if(active.count(v)) fail("requests: cyclic value cannot be JSON encoded");
            active[v]=true;
            std::string out="["; for(size_t i=0;i<v->as.list.len;i++){if(i)out+=',';if(v->as.list.storageKind==P_LIST_INT)out+=std::to_string(v->as.list.intItems[i]);else if(v->as.list.storageKind==P_LIST_BOOL)out+=((int8_t*)v->as.list.intItems)[i]?"true":"false";else if(v->as.list.storageKind==P_LIST_FLOAT){double d=((double*)v->as.list.intItems)[i];if(!std::isfinite(d))out+="null";else{char b[64];std::snprintf(b,sizeof b,"%.17g",d);out+=b;}}else out+=jsonEncode(v->as.list.items[i],depth+1,active);} active.erase(v);return out+"]";
        }
        case V_MAP: {
            if(active.count(v)) fail("requests: cyclic value cannot be JSON encoded");
            active[v]=true;
            std::string out="{"; bool first=true;
            for(Entry *e=v->as.map.first;e;e=e->next){PValue*k=deref(e->keyValue);if(!k||tagof(k) != V_STRING)fail("requests: JSON object keys must be strings");if(!first)out+=',';first=false;out+=jsonEncode(k,depth+1,active);out+=':';out+=jsonEncode(e->value,depth+1,active);}
            active.erase(v);return out+"}";
        }
        default: fail("requests: unsupported value in JSON body");
    }
}
PValue *jsonDecode(yyjson_val *v,int depth) {
    if(depth>256)return nullptr;
    switch(yyjson_get_type(v)) {
        case YYJSON_TYPE_NULL:return p_nil(); case YYJSON_TYPE_BOOL:return p_bool(yyjson_get_bool(v));
        case YYJSON_TYPE_NUM:if(yyjson_is_sint(v))return p_int(yyjson_get_sint(v));if(yyjson_is_uint(v)&&yyjson_get_uint(v)<=INT64_MAX)return p_int((long long)yyjson_get_uint(v));return p_float(yyjson_get_num(v));
        case YYJSON_TYPE_STR:return p_string_len(yyjson_get_str(v),(int64_t)yyjson_get_len(v));
        case YYJSON_TYPE_ARR:{PValue*l=p_list();yyjson_arr_iter it=yyjson_arr_iter_with(v);yyjson_val*x;while((x=yyjson_arr_iter_next(&it))){PValue*child=jsonDecode(x,depth+1);if(!child)return nullptr;p_list_add(l,child);}return l;}
        case YYJSON_TYPE_OBJ:{PValue*m=p_map();yyjson_obj_iter it=yyjson_obj_iter_with(v);yyjson_val*k;while((k=yyjson_obj_iter_next(&it))){std::string key(yyjson_get_str(k),yyjson_get_len(k));PValue*child=jsonDecode(yyjson_obj_iter_get_val(k),depth+1);if(!child)return nullptr;p_index_set_string(m,key.c_str(),child);}return m;}
        default:fail("requests.Response.json: unsupported JSON value");
    }
}

struct Session { CURL *easy=nullptr; std::mutex mutex; bool closed=false; bool cookies=true; PValue *defaults=nullptr; ~Session(){ if(easy&&g_curl.cleanup)g_curl.cleanup(easy); } };
std::mutex g_sessionsMutex;
std::vector<std::unique_ptr<Session>> g_sessions;
Session *newSession() {
    if(!curlAvailable())fail("requests: libcurl runtime not available (install libcurl)");
    auto s=std::make_unique<Session>(); s->easy=g_curl.init(); if(!s->easy)fail("requests.session: could not allocate HTTP client");
    static const char emptyCookieFile[]="";
    if(g_curl.setopt(s->easy,O_COOKIEFILE,emptyCookieFile)!=CURLE_OK)fail("requests.session: could not enable cookie jar");
    Session *p=s.get(); {std::lock_guard<std::mutex> guard(g_sessionsMutex);g_sessions.push_back(std::move(s));}
    return p;
}
PValue *doRequest(const std::string &method,const std::string &url,PValue *opts,Session *session);
PValue *responseText(PEnv *env,int64_t,PValue**) { PValue*v=deref(p_env_get(env,"body"));return v?v:p_string(""); }
PValue *responseBytes(PEnv *env,int64_t n,PValue **a) { return responseText(env,n,a); }
PValue *responseHeader(PEnv *env,int64_t n,PValue **a) {
    if(!n)rawi::fail(P_ERR_TYPE,"requests.Response.header: expects a header name");
    std::string name;if(!stringValue(a[0],name))rawi::fail(P_ERR_TYPE,"requests.Response.header: name must be a string");
    PValue *headers=deref(p_env_get(env,"headers"));PValue *v=get(headers,lower(name).c_str());
    return v?v:(n>1?deref(a[1]):p_nil());
}
PValue *responseRaise(PEnv *env,int64_t,PValue**) {
    PValue *v=deref(p_env_get(env,"status"));int64_t code=v&&p_is_int(v)?(int64_t)p_as_int(v):0;
    if(code>=400)fail("requests.Response: HTTP status "+std::to_string(code));
    return p_nil();
}
PValue *responseJson(PEnv *env,int64_t n,PValue **a) {
    PValue *v=deref(p_env_get(env,"body")); if(!v||tagof(v) != V_STRING)fail("requests.Response.json: body is not text");
    yyjson_read_err err{}; yyjson_doc *doc=yyjson_read_opts(v->as.string.data,(size_t)v->as.string.len,0,nullptr,&err);
    if(!doc){std::string m="requests.Response.json: ";m+=err.msg?err.msg:"invalid JSON";m+=" at byte ";m+=std::to_string(err.pos);fail(m);}
    PValue *out=jsonDecode(yyjson_doc_get_root(doc),0); yyjson_doc_free(doc);if(!out)fail("requests.Response.json: nesting exceeds Piskra limit (256)");return out;
}
void addMethod(PValue *map,const char *name,PFunction fn,PEnv *env) { p_index_set_string(map,name,p_function(fn,env,"",0,0,0)); }
PValue *doRequest(const std::string &method,const std::string &inputUrl,PValue *opts,Session *session) {
    PValue *defaults=session?session->defaults:nullptr;
    std::string requestUrl=inputUrl;
    if(!safeUrl(requestUrl)) {
        std::string base=valueString(getEither(opts,defaults,"baseURL"));
        if(base.empty())fail("requests: URL must use http or https and contain no whitespace");
        while(!base.empty()&&base.back()=='/')base.pop_back();
        std::string suffix=inputUrl; while(!suffix.empty()&&suffix.front()=='/')suffix.erase(suffix.begin());
        requestUrl=base+"/"+suffix;
    }
    if(!safeUrl(requestUrl))fail("requests: URL must use http or https and contain no whitespace");
    if(!curlAvailable())fail("requests: libcurl runtime not available (install libcurl)");
    std::string url=requestUrl;
    PValue *params=getEither(opts,defaults,"params");
    if(params) {
        size_t hash=url.find('#'); std::string fragment=hash==std::string::npos?"":url.substr(hash); if(hash!=std::string::npos)url.resize(hash);
        bool first=url.find('?')==std::string::npos;
        auto addParam=[&](const std::string &k,PValue *v){url+=(first?"?":"&");first=false;url+=percentEncode(k);url+="=";url+=percentEncode(valueString(v));};
        PValue *pv=deref(params);
        if(pv&&tagof(pv) == V_MAP)for(Entry*e=pv->as.map.first;e;e=e->next){PValue*k=deref(e->keyValue);if(k&&tagof(k) == V_STRING)addParam(std::string(k->as.string.data,(size_t)k->as.string.len),e->value);}
        else if(pv&&tagof(pv) == V_LIST)for(size_t i=0;i<pv->as.list.len;i++){PValue*pair=deref(pv->as.list.items[i]);if(pair&&tagof(pair) == V_LIST&&pair->as.list.len>=2){PValue*k=deref(pair->as.list.items[0]);if(k&&tagof(k) == V_STRING)addParam(std::string(k->as.string.data,(size_t)k->as.string.len),pair->as.list.items[1]);}}
        url+=fragment;
    }
    std::string body;
    bool hasBody=false;
    PValue *jsonBody=getEither(opts,defaults,"json");
    if(jsonBody){std::unordered_map<PValue*,bool> active;body=jsonEncode(jsonBody,0,active);hasBody=true;}
    else if(PValue *b=getEither(opts,defaults,"body")){body=valueString(b);hasBody=true;}
    else if(PValue *form=getEither(opts,defaults,"form")) {
        form=deref(form); bool first=true;
        if(tagof(form) == V_MAP)for(Entry*e=form->as.map.first;e;e=e->next){PValue*k=deref(e->keyValue);if(!k||tagof(k) != V_STRING)continue;if(!first)body+='&';first=false;body+=percentEncode(std::string(k->as.string.data,(size_t)k->as.string.len));body+='=';body+=percentEncode(valueString(e->value));}
        hasBody=true;
    }
    std::map<std::string,std::string> requestHeaders;
    auto collectHeaders=[&](PValue *h){h=deref(h);if(h&&tagof(h) == V_MAP)for(Entry*e=h->as.map.first;e;e=e->next){PValue*k=deref(e->keyValue);if(k&&tagof(k) == V_STRING)requestHeaders[lower(std::string(k->as.string.data,(size_t)k->as.string.len))]=valueString(e->value);}};
    collectHeaders(get(defaults,"headers")); collectHeaders(get(opts,"headers"));
    bool autoContentType=false;
    if(jsonBody && !requestHeaders.count("content-type")){requestHeaders["content-type"]="application/json";autoContentType=true;}
    if(!jsonBody && getEither(opts,defaults,"form") && !requestHeaders.count("content-type")){requestHeaders["content-type"]="application/x-www-form-urlencoded";autoContentType=true;}
    PValue *cookieMap=getEither(opts,defaults,"cookies");
    if(cookieMap&&tagof(deref(cookieMap))==V_MAP){std::string cookies;for(Entry*e=deref(cookieMap)->as.map.first;e;e=e->next){PValue*k=deref(e->keyValue);if(!k||tagof(k) != V_STRING)continue;if(!cookies.empty())cookies+="; ";cookies+=k->as.string.data;cookies+="=";cookies+=valueString(e->value);}if(!cookies.empty())requestHeaders["cookie"]=cookies;}
    std::string bearer=valueString(getEither(opts,defaults,"bearer"));
    if(!bearer.empty()){bool found=false;for(auto&kv:requestHeaders)if(lower(kv.first)=="authorization")found=true;if(!found)requestHeaders["authorization"]="Bearer "+bearer;}
    long long timeout=intOption(opts,"timeout",intOption(defaults,"timeout",30)); long long connectTimeout=intOption(opts,"connectTimeout",intOption(defaults,"connectTimeout",std::min<long long>(10,timeout)));
    long long maxBytes=intOption(opts,"maxBytes",intOption(defaults,"maxBytes",16*1024*1024)); long long maxRequestBytes=intOption(opts,"maxRequestBytes",intOption(defaults,"maxRequestBytes",16*1024*1024)); long long maxRedirects=intOption(opts,"maxRedirects",intOption(defaults,"maxRedirects",5));
    if(timeout<1||timeout>3600||connectTimeout<1||connectTimeout>timeout)fail("requests: timeout must be 1..3600 seconds and connectTimeout must not exceed timeout");
    if(maxBytes<1||maxBytes>1024LL*1024*1024)fail("requests: maxBytes must be between 1 byte and 1 GiB");
    if(maxRequestBytes<1||maxRequestBytes>1024LL*1024*1024||(long long)body.size()>maxRequestBytes)fail("requests: request body exceeds maxRequestBytes");
    if(url.size()>1024*1024)fail("requests: URL exceeds 1 MiB");
    if(maxRedirects<0||maxRedirects>20)fail("requests: maxRedirects must be between 0 and 20");
    bool follow=truth(getEither(opts,defaults,"followRedirects"),true), verify=truth(getEither(opts,defaults,"verifyTLS"),true);
    std::string userAgent=valueString(getEither(opts,defaults,"userAgent"));if(userAgent.empty())userAgent="Piskra-requests/1.0";
    std::string proxy=valueString(getEither(opts,defaults,"proxy"));
    PValue *auth=getEither(opts,defaults,"auth");
    std::string authUser=valueString(get(auth,"username")), authPass=valueString(get(auth,"password"));
    std::string currentMethod=method; if(currentMethod.empty())fail("requests: method must not be empty");
    for(char &c:currentMethod)c=(char)std::toupper((unsigned char)c);
    if(!headerToken(currentMethod)||currentMethod.size()>32)fail("requests: method must be a valid HTTP token of at most 32 characters");
    size_t outboundHeaderBytes=0;
    for(const auto &kv:requestHeaders){if(!headerToken(kv.first)||!safeHeaderValue(kv.second))fail("requests: invalid header name or value");if(kv.first.size()+kv.second.size()+4>65536-outboundHeaderBytes)fail("requests: request headers exceed 64 KiB");outboundHeaderBytes+=kv.first.size()+kv.second.size()+4;}
    if(!safeHeaderValue(userAgent)||!safeHeaderValue(proxy)||!safeHeaderValue(authUser)||!safeHeaderValue(authPass)||!safeHeaderValue(bearer))fail("requests: header, proxy, and credential values must not contain line breaks");
    CURL *easy;
    std::unique_lock<std::mutex> sessionLock;
    bool ownEasy=!session;
    if(session){
        sessionLock=std::unique_lock<std::mutex>(session->mutex);
        if(session->closed){sessionLock.unlock();fail("requests.Session: session is closed");}
        easy=session->easy;
    } else {easy=g_curl.init();if(!easy)fail("requests: could not allocate HTTP client");}
    std::string currentUrl=url, originalOrigin=originOf(url);
    Transfer transfer; transfer.cap=(size_t)maxBytes;
    char errorBuffer[256]={0}; curl_slist *headers=nullptr;
    auto cleanup=[&](){if(ownEasy&&easy){g_curl.cleanup(easy);easy=nullptr;}else if(easy)g_curl.reset(easy);if(headers){g_curl.slistFree(headers);headers=nullptr;}};
    auto abortRequest=[&](const std::string &message)->void { cleanup(); if(sessionLock.owns_lock())sessionLock.unlock(); fail(message); };
    std::string effectiveUrl; int64_t status=0; double elapsed=0; bool didRedirect=false; int64_t redirects=0;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(timeout);
    for(;;) {
        auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
        if(remaining<=0)abortRequest("requests: total timeout");
        if(!safeUrl(currentUrl))abortRequest("requests: redirect target must use http or https");
        g_curl.reset(easy);
        if(headers){g_curl.slistFree(headers);headers=nullptr;}
        transfer.body.clear(); transfer.headers.clear(); transfer.values.clear(); transfer.tooLarge=false; transfer.headerBytes=0; transfer.headersTooLarge=false;
        std::memset(errorBuffer,0,sizeof errorBuffer);
        auto setL=[&](int opt,long value){return g_curl.setopt(easy,opt,value)==CURLE_OK;};
        auto setP=[&](int opt,const void *value){return g_curl.setopt(easy,opt,value)==CURLE_OK;};
        bool ok=setP(O_URL,currentUrl.c_str()) && setL(O_NOSIGNAL,1) && setL(O_TIMEOUT_MS,(long)remaining) && setL(O_CONNECTTIMEOUT_MS,(long)std::min<long long>(remaining,connectTimeout*1000)) && setL(O_FOLLOWLOCATION,0) && setP(O_ERRORBUFFER,errorBuffer) && setP(O_WRITEFUNCTION,(const void*)bodyCallback) && setP(O_WRITEDATA,&transfer) && setP(O_HEADERFUNCTION,(const void*)headerCallback) && setP(O_HEADERDATA,&transfer) && setP(O_USERAGENT,userAgent.c_str()) && setP(O_ACCEPT_ENCODING,"") && setL(O_SSL_VERIFYPEER,verify?1:0) && setL(O_SSL_VERIFYHOST,verify?2:0);
        if(session&&session->cookies){static const char empty[]="";ok=ok&&setP(O_COOKIEFILE,empty);}
        if(!proxy.empty())ok=ok&&setP(O_PROXY,proxy.c_str());
        if((!authUser.empty()||!authPass.empty())&&(!didRedirect||originOf(currentUrl)==originalOrigin)){std::string auth=authUser+":"+authPass;ok=ok&&setP(O_USERPWD,auth.c_str());}
        for(auto &kv:requestHeaders) {
            if(didRedirect && originOf(currentUrl)!=originalOrigin && (lower(kv.first)=="authorization"||lower(kv.first)=="proxy-authorization"||lower(kv.first)=="cookie"||lower(kv.first)=="cookie2"))continue;
            std::string hline=kv.first+": "+kv.second; headers=g_curl.slistAppend(headers,hline.c_str());
        }
        if(headers)ok=ok&&setP(O_HTTPHEADER,headers);
        if(hasBody){ok=ok&&setP(O_POSTFIELDS,body.data())&&g_curl.setopt(easy,O_POSTFIELDSIZE_LARGE,(long long)body.size())==CURLE_OK;}
        if(currentMethod=="HEAD")ok=ok&&setL(O_NOBODY,1);
        ok=ok&&setP(O_CUSTOMREQUEST,currentMethod.c_str());
        if(!ok)abortRequest("requests: libcurl rejected a request option");
        int rc=g_curl.perform(easy);
        double legTime=0; long curlStatus=0; g_curl.getinfo(easy,I_RESPONSE_CODE,&curlStatus); status=curlStatus; g_curl.getinfo(easy,I_TOTAL_TIME,&legTime);elapsed+=legTime;
        char *eff=nullptr; if(g_curl.getinfo(easy,I_EFFECTIVE_URL,&eff)==CURLE_OK&&eff)effectiveUrl=eff;else effectiveUrl=currentUrl;
        if(rc!=CURLE_OK){std::string why=transfer.tooLarge?"response exceeded maxBytes":transfer.headersTooLarge?"response headers exceeded 64 KiB":(errorBuffer[0]?errorBuffer:g_curl.strerror(rc));abortRequest("requests: "+why);}
        auto loc=transfer.headers.find("location");
        bool redirectStatus=status==301||status==302||status==303||status==307||status==308;
        if(follow&&redirectStatus&&loc!=transfer.headers.end()) {
            if(redirects>=maxRedirects)abortRequest("requests: redirect limit exceeded");
            std::string next=piskra_http::resolveRedirect(currentUrl,loc->second);
            if((status==303&&currentMethod!="HEAD")||((status==301||status==302)&&currentMethod=="POST")){currentMethod="GET";body.clear();hasBody=false;if(autoContentType)requestHeaders.erase("content-type");}
            didRedirect=true;currentUrl=next;redirects++;continue;
        }
        break;
    }
    g_curl.reset(easy); if(headers)g_curl.slistFree(headers); if(ownEasy)g_curl.cleanup(easy);
    PValue *res=p_map(), *respHeaders=p_map(), *multi=p_map(), *responseCookies=p_map();
    for(auto &kv:transfer.headers)addHeader(respHeaders,kv.first,kv.second);
    auto setCookies=transfer.values.find("set-cookie");
    if(setCookies!=transfer.values.end())for(const std::string &sc:setCookies->second){size_t semi=sc.find(';'), eq=sc.find('=');if(eq!=std::string::npos&&(semi==std::string::npos||eq<semi)){std::string ck=trim(sc.substr(0,eq)),cv=trim(sc.substr(eq+1,(semi==std::string::npos?sc.size():semi)-eq-1));addHeader(responseCookies,ck,cv);}}
    for(auto &kv:transfer.values){PValue*l=p_list();for(auto&x:kv.second)p_list_add(l,p_string_len(x.data(),(int64_t)x.size()));p_index_set_string(multi,kv.first.c_str(),l);}
    p_index_set_string(res,"headers",respHeaders);p_index_set_string(res,"headerValues",multi);p_index_set_string(res,"cookies",responseCookies);
    p_index_set_string(res,"body",p_string_len(transfer.body.data(),(int64_t)transfer.body.size()));
    p_index_set_string(res,"status",p_int(status));p_index_set_string(res,"statusText",p_string_len(transfer.statusText.data(),(int64_t)transfer.statusText.size()));p_index_set_string(res,"url",p_string_len(effectiveUrl.data(),(int64_t)effectiveUrl.size()));
    p_index_set_string(res,"ok",p_bool(status>=200&&status<300));p_index_set_string(res,"redirected",p_bool(didRedirect));p_index_set_string(res,"redirectCount",p_int(redirects));
    p_index_set_string(res,"elapsed",p_float(elapsed));p_index_set_string(res,"bytesReceived",p_int((long long)transfer.body.size()));
    auto ctype=transfer.headers.find("content-type");if(ctype!=transfer.headers.end())addHeader(res,"contentType",ctype->second);else addHeader(res,"contentType","");
    PEnv *env=p_env_new(nullptr);p_env_define(env,"body",p_index_string(res,"body"));p_env_define(env,"headers",respHeaders);p_env_define(env,"status",p_int(status));
    addMethod(res,"text",responseText,env);addMethod(res,"bytes",responseBytes,env);addMethod(res,"json",responseJson,env);
    p_index_set_string(res,"header",p_function(responseHeader,env,"",2,0,0));addMethod(res,"raiseForStatus",responseRaise,env);
    return res;
}
PValue *doRequestLow(const std::string &method, const std::string &url, PValue *opts);

PValue *biRequest(PEnv *,int64_t n,PValue **a){
    if(n<2)rawi::fail(P_ERR_TYPE,"requests.request: expects (method, url[, options])");
    std::string method,url;if(!stringValue(a[0],method)||!stringValue(a[1],url))rawi::fail(P_ERR_TYPE,"requests.request: method and URL must be strings");
    for(char &c:method)c=(char)std::toupper((unsigned char)c);
    if(lower(url).rfind("https://",0)==0)return doRequest(method,url,n>2?deref(a[2]):nullptr,nullptr);
    return doRequestLow(method,url,n>2?deref(a[2]):nullptr);
}
PValue *methodCall(const char *method,int64_t n,PValue **a) {
    if(!n)rawi::fail(P_ERR_TYPE,"requests: expects a URL string");
    std::string url;
    if(!stringValue(a[0],url))rawi::fail(P_ERR_TYPE,"requests: URL must be a string");
    if(lower(url).rfind("https://",0)==0)return doRequest(method,url,n>1?deref(a[1]):nullptr,nullptr);
    return doRequestLow(method,url,n>1?deref(a[1]):nullptr);
}
#define HTTP_METHOD_FN(name,verb) PValue *name(PEnv*,int64_t n,PValue**a){return methodCall(verb,n,a);}
HTTP_METHOD_FN(biGet,"GET") HTTP_METHOD_FN(biPost,"POST") HTTP_METHOD_FN(biPut,"PUT") HTTP_METHOD_FN(biPatch,"PATCH") HTTP_METHOD_FN(biDelete,"DELETE") HTTP_METHOD_FN(biHead,"HEAD") HTTP_METHOD_FN(biOptions,"OPTIONS")
Session *sessionFromEnv(PEnv *env) { PValue *v=deref(p_env_get(env,"state")); return v&&p_is_int(v)?(Session*)(intptr_t)p_as_int(v):nullptr; }
PValue *sessionRequest(PEnv *env,int64_t n,PValue **a){
    if(n<2)rawi::fail(P_ERR_TYPE,"Session.request: expects (method, url[, options])");
    std::string method,url;if(!stringValue(a[0],method)||!stringValue(a[1],url))rawi::fail(P_ERR_TYPE,"Session.request: method and URL must be strings");
    Session*s=sessionFromEnv(env);return doRequest(method,url,n>2?deref(a[2]):nullptr,s);
}
PValue *sessionMethod(PEnv *env,const char *method,int64_t n,PValue **a) {
    if(!n)rawi::fail(P_ERR_TYPE,"Session: expects URL");
    std::string url;
    if(!stringValue(a[0],url))rawi::fail(P_ERR_TYPE,"Session: URL must be a string");
    Session*s=sessionFromEnv(env);
    return doRequest(method,url,n>1?deref(a[1]):nullptr,s);
}
#define SESSION_FN(name,verb) PValue *name(PEnv*e,int64_t n,PValue**a){return sessionMethod(e,verb,n,a);}
SESSION_FN(sessGet,"GET") SESSION_FN(sessPost,"POST") SESSION_FN(sessPut,"PUT") SESSION_FN(sessPatch,"PATCH") SESSION_FN(sessDelete,"DELETE") SESSION_FN(sessHead,"HEAD") SESSION_FN(sessOptions,"OPTIONS")
PValue *sessionClose(PEnv *env,int64_t,PValue**){Session*s=sessionFromEnv(env);if(!s)return p_nil();std::lock_guard<std::mutex> l(s->mutex);if(!s->closed){s->closed=true;g_curl.cleanup(s->easy);s->easy=nullptr;}return p_nil();}
PValue *sessionIsClosed(PEnv *env,int64_t,PValue**){Session*s=sessionFromEnv(env);if(!s)return p_bool(1);std::lock_guard<std::mutex> l(s->mutex);return p_bool(s->closed);}
PValue *biSession(PEnv *,int64_t n,PValue**a){
    Session*s=newSession(); if(n&&deref(a[0])&&tagof(deref(a[0]))==V_MAP)s->defaults=p_retain(deref(a[0]));PValue*m=p_map();PEnv*e=p_env_new(nullptr);p_env_define(e,"state",p_int((long long)(intptr_t)s));
    p_index_set_string(m,"request",p_function(sessionRequest,e,"",3,0,0));
    p_index_set_string(m,"get",p_function(sessGet,e,"",2,0,0));p_index_set_string(m,"post",p_function(sessPost,e,"",2,0,0));p_index_set_string(m,"put",p_function(sessPut,e,"",2,0,0));p_index_set_string(m,"patch",p_function(sessPatch,e,"",2,0,0));p_index_set_string(m,"delete",p_function(sessDelete,e,"",2,0,0));p_index_set_string(m,"head",p_function(sessHead,e,"",2,0,0));p_index_set_string(m,"options",p_function(sessOptions,e,"",2,0,0));p_index_set_string(m,"close",p_function(sessionClose,e,"",0,0,0));p_index_set_string(m,"isClosed",p_function(sessionIsClosed,e,"",0,0,0));return m;
}
// ===================== low-level HTTP library integration =====================
// The functions below build on piskra_http (runtime/http_lib.*): a from-scratch,
// dependency-free HTTP/1.1 engine that does its own socket I/O, parsing, and
// connection pooling. They give Piskra a controllable, inspectable HTTP path
// that works even when libcurl is unavailable (plaintext http only).

static std::mutex g_lowMtx;
static long long g_lowNextId = 1;
static std::map<long long, std::shared_ptr<piskra_http::Connection>> g_lowConns;

// Build the same response-map shape as doRequest so callers can use .text/.json
// /.header/.raiseForStatus uniformly.
PValue *buildLowResponse(const piskra_http::HttpResponse &r) {
    PValue *res = p_map(), *respHeaders = p_map(), *multi = p_map(), *responseCookies = p_map();
    for (const auto &kv : r.headerValues) {
        PValue *l = p_list();
        for (const auto &v : kv.second) p_list_add(l, p_string_len(v.data(), (int64_t)v.size()));
        p_index_set_string(multi, kv.first.c_str(), l);
        if (!kv.second.empty()) addHeader(respHeaders, kv.first, kv.second.back());
    }
    auto sc = r.headerValues.find("set-cookie");
    if (sc != r.headerValues.end())
        for (const std::string &c : sc->second) {
            size_t semi = c.find(';'), eq = c.find('=');
            if (eq != std::string::npos && (semi == std::string::npos || eq < semi)) {
                std::string ck = trim(c.substr(0, eq)), cv = trim(c.substr(eq + 1, (semi == std::string::npos ? c.size() : semi) - eq - 1));
                addHeader(responseCookies, ck, cv);
            }
        }
    p_index_set_string(res, "headers", respHeaders);
    p_index_set_string(res, "headerValues", multi);
    p_index_set_string(res, "cookies", responseCookies);
    p_index_set_string(res, "body", p_string_len(r.body.data(), (int64_t)r.body.size()));
    p_index_set_string(res, "status", p_int(r.statusCode));
    p_index_set_string(res, "statusText", p_string_len(r.statusText.data(), (int64_t)r.statusText.size()));
    p_index_set_string(res, "url", p_string_len(r.url.data(), (int64_t)r.url.size()));
    p_index_set_string(res, "ok", p_bool(r.statusCode >= 200 && r.statusCode < 300));
    p_index_set_string(res, "redirected", p_bool(r.redirectCount > 0));
    p_index_set_string(res, "redirectCount", p_int(r.redirectCount));
    p_index_set_string(res, "elapsed", p_float(r.elapsedSec));
    p_index_set_string(res, "bytesReceived", p_int((long long)r.body.size()));
    auto ct = r.headerMap.find("content-type");
    addHeader(res, "contentType", ct != r.headerMap.end() ? ct->second : "");
    PEnv *env = p_env_new(nullptr);
    p_env_define(env, "body", p_index_string(res, "body"));
    p_env_define(env, "headers", respHeaders);
    p_env_define(env, "status", p_int(r.statusCode));
    addMethod(res, "text", responseText, env);
    addMethod(res, "bytes", responseBytes, env);
    addMethod(res, "json", responseJson, env);
    p_index_set_string(res, "header", p_function(responseHeader, env, "", 2, 0, 0));
    addMethod(res, "raiseForStatus", responseRaise, env);
    return res;
}

// Translate a Piskra options map into http_lib request/options.
void applyLowOptions(PValue *opts, piskra_http::HttpOptions &ho, piskra_http::HttpRequest &req) {
    opts = deref(opts);
    PValue *headers = get(opts, "headers");
    headers = deref(headers);
    if (headers && tagof(headers) == V_MAP) {
        size_t bytes = 0;
        for (Entry *e = headers->as.map.first; e; e = e->next) {
            PValue *k = deref(e->keyValue);
            if (k && tagof(k) == V_STRING) {
                std::string name = lower(std::string(k->as.string.data, (size_t)k->as.string.len));
                std::string val = valueString(e->value);
                if (!headerToken(name) || !safeHeaderValue(val)) fail("requests: invalid header name or value");
                if (name.size() + val.size() + 4 > 65536 - bytes) fail("requests: request headers exceed 64 KiB");
                bytes += name.size() + val.size() + 4;
                req.headers[name] = val;
            }
        }
    }
    PValue *cookies = get(opts, "cookies");
    cookies = deref(cookies);
    if (cookies && tagof(cookies) == V_MAP) {
        std::string value;
        for (Entry *e = cookies->as.map.first; e; e = e->next) {
            PValue *k = deref(e->keyValue); if (!k || tagof(k) != V_STRING) continue;
            if (!value.empty()) value += "; ";
            value += std::string(k->as.string.data, (size_t)k->as.string.len) + "=" + valueString(e->value);
        }
        if (!value.empty()) { if (!safeHeaderValue(value)) fail("requests: invalid header name or value"); req.headers["cookie"] = value; }
    }
    PValue *params = get(opts, "params");
    if (params) {
        std::string q; bool first = req.path.find('?') == std::string::npos;
        auto addParam = [&](const std::string &k, PValue *v) { q += (first ? "?" : "&"); first = false; q += percentEncode(k); q += "="; q += percentEncode(valueString(v)); };
        PValue *pv = deref(params);
        if (pv && tagof(pv) == V_MAP) for (Entry *e = pv->as.map.first; e; e = e->next) { PValue *k = deref(e->keyValue); if (k && tagof(k) == V_STRING) addParam(std::string(k->as.string.data, (size_t)k->as.string.len), e->value); }
        else if (pv && tagof(pv) == V_LIST) for (size_t i = 0; i < pv->as.list.len; i++) { PValue *pair = deref(pv->as.list.items[i]); if (pair && tagof(pair) == V_LIST && pair->as.list.len >= 2) { PValue *k = deref(pair->as.list.items[0]); if (k && tagof(k) == V_STRING) addParam(std::string(k->as.string.data, (size_t)k->as.string.len), pair->as.list.items[1]); } }
        req.path += q;
    }
    PValue *jsonBody = get(opts, "json");
    if (jsonBody) { std::unordered_map<PValue*, bool> active; req.body = jsonEncode(jsonBody, 0, active); if (!req.headers.count("content-type")) req.headers["content-type"] = "application/json"; }
    else if (PValue *b = get(opts, "body")) { req.body = valueString(b); }
    else if (PValue *form = get(opts, "form")) {
        form = deref(form);
        if (tagof(form) == V_MAP) {
            std::string body; bool first = true;
            for (Entry *e = form->as.map.first; e; e = e->next) {
                PValue *k = deref(e->keyValue); if (!k || tagof(k) != V_STRING) continue;
                if (!first) body += '&';
                first = false;
                body += percentEncode(std::string(k->as.string.data, (size_t)k->as.string.len)); body += '='; body += percentEncode(valueString(e->value));
            }
            req.body = body; if (!req.headers.count("content-type")) req.headers["content-type"] = "application/x-www-form-urlencoded";
        }
    }
    long long t = intOption(opts, "timeout", 30);
    ho.totalTimeoutMs = (int)(t * 1000);
    ho.connectTimeoutMs = (int)(intOption(opts, "connectTimeout", std::min<long long>(10, t)) * 1000);
    ho.readTimeoutMs = (int)(intOption(opts, "readTimeout", t) * 1000);
    ho.maxBodyBytes = intOption(opts, "maxBytes", 16 * 1024 * 1024);
    ho.followRedirects = truth(get(opts, "followRedirects"), true);
    ho.maxRedirects = (int)intOption(opts, "maxRedirects", 5);
    ho.keepAlive = truth(get(opts, "keepAlive"), true);
    std::string ua = valueString(get(opts, "userAgent")); if (!ua.empty()) ho.userAgent = ua;
    std::string bearer = valueString(get(opts, "bearer")); if (!safeHeaderValue(bearer)) fail("requests: invalid header name or value"); if (!bearer.empty()) ho.bearer = bearer;
    PValue *auth = get(opts, "auth"); std::string au = valueString(get(auth, "username")), ap = valueString(get(auth, "password"));
    if (!safeHeaderValue(au) || !safeHeaderValue(ap)) fail("requests: invalid header name or value");
    if (!au.empty() || !ap.empty()) { ho.username = au; ho.password = ap; }
    std::string hv = valueString(get(opts, "httpVersion")); if (!hv.empty()) ho.httpVersion = hv;
}

// Pre-flight bounds validation for the low-level engine (mirrors the libcurl
// path so behavior stays consistent for http:// requests). Invalid options
// fail before any network I/O.
void validateLowOptions(PValue *opts) {
    opts = deref(opts);
    if (!opts || tagof(opts) != V_MAP) return;
    long long timeout = intOption(opts, "timeout", 30);
    if (timeout < 1 || timeout > 3600) fail("requests: timeout must be 1..3600 seconds");
    long long connectTimeout = intOption(opts, "connectTimeout", std::min<long long>(10, timeout));
    if (connectTimeout < 1 || connectTimeout > timeout) fail("requests: connectTimeout must be 1..timeout seconds");
    long long maxBytes = intOption(opts, "maxBytes", 16 * 1024 * 1024);
    if (maxBytes < 1 || maxBytes > 1024LL * 1024 * 1024) fail("requests: maxBytes must be between 1 byte and 1 GiB");
    long long maxRedirects = intOption(opts, "maxRedirects", 5);
    if (maxRedirects < 0 || maxRedirects > 20) fail("requests: maxRedirects must be between 0 and 20");
    long long readTimeout = intOption(opts, "readTimeout", timeout);
    if (readTimeout < 1 || readTimeout > timeout) fail("requests: readTimeout must be 1..timeout seconds");
    long long maxRequestBytes = intOption(opts, "maxRequestBytes", 16 * 1024 * 1024);
    if (maxRequestBytes < 1 || maxRequestBytes > 1024LL * 1024 * 1024) fail("requests: maxRequestBytes must be between 1 byte and 1 GiB");
}

PValue *doRequestLow(const std::string &method, const std::string &url, PValue *opts) {
    if (method.empty() || !headerToken(method) || method.size() > 32) fail("requests: method must be a valid HTTP token of at most 32 characters");
    std::string scheme, host, path; int port;
    if (!piskra_http::parseUrl(url, scheme, host, port, path, nullptr)) fail("requests: invalid URL");
    piskra_http::HttpRequest req; req.method = method; req.scheme = scheme; req.host = host; req.port = port; req.path = path;
    validateLowOptions(opts);
    piskra_http::HttpOptions ho;
    applyLowOptions(opts, ho, req);
    if ((long long)req.body.size() > intOption(opts, "maxRequestBytes", 16 * 1024 * 1024)) fail("requests: request body exceeds maxRequestBytes");
    if (url.size() > 1024 * 1024) fail("requests: URL exceeds 1 MiB");
    piskra_http::HttpResponse out; std::string err;
    piskra_http::HttpErr e = piskra_http::exchange(req, ho, out, err);
    if (e == piskra_http::HttpErr::TlsUnsupported && !out.url.empty() && curlAvailable()) {
        PValue *safe = p_map();
        if (opts && tagof(opts) == V_MAP) for (Entry *en = opts->as.map.first; en; en = en->next) {
            PValue *key = deref(en->keyValue); if (!key || tagof(key) != V_STRING) continue;
            std::string k(key->as.string.data, (size_t)key->as.string.len);
            if (k == "headers" || k == "cookies" || k == "bearer" || k == "auth" || k == "json" || k == "form" || k == "body" || k == "params") continue;
            p_index_set_string(safe, k.c_str(), en->value);
        }
        PValue *headers = get(opts, "headers"); headers = deref(headers);
        if (headers && tagof(headers) == V_MAP) {
            PValue *clean = p_map();
            for (Entry *en = headers->as.map.first; en; en = en->next) {
                PValue *key = deref(en->keyValue); if (!key || tagof(key) != V_STRING) continue;
                std::string k(key->as.string.data, (size_t)key->as.string.len), l = lower(k);
                if (l != "authorization" && l != "proxy-authorization" && l != "cookie" && l != "cookie2") p_index_set_string(clean, k.c_str(), en->value);
            }
            p_index_set_string(safe, "headers", clean);
        }
        if (!out.requestBody.empty()) p_index_set_string(safe, "body", p_string_len(out.requestBody.data(), (int64_t)out.requestBody.size()));
        if (ho.maxRedirects > out.redirectCount) p_index_set_string(safe, "maxRedirects", p_int(ho.maxRedirects - out.redirectCount));
        else p_index_set_string(safe, "followRedirects", p_bool(0));
        PValue *result = doRequest(out.requestMethod, out.url, safe, nullptr);
        PValue *redirects = p_index_string(result, "redirectCount");
        long long more = redirects && p_is_int(redirects) ? p_as_int(redirects) : 0;
        p_index_set_string(result, "redirected", p_bool(true));
        p_index_set_string(result, "redirectCount", p_int(out.redirectCount + more));
        return result;
    }
    if (e != piskra_http::HttpErr::None) fail("requests: " + std::string(piskra_http::errString(e)) + (err.empty() ? "" : (" (" + err + ")")));
    return buildLowResponse(out);
}

PValue *biRaw(PEnv *, int64_t n, PValue **a) {
    if (n < 2) rawi::fail(P_ERR_TYPE, "requests.raw: expects (method, url[, options])");
    std::string method, url;
    if (!stringValue(a[0], method) || !stringValue(a[1], url)) rawi::fail(P_ERR_TYPE, "requests.raw: method and URL must be strings");
    for (char &c : method) c = (char)std::toupper((unsigned char)c);
    // https is handled by the libcurl-backed path (TLS); the low-level engine is plaintext.
    if (lower(url).rfind("https://", 0) == 0) {
        if (curlAvailable()) return doRequest(method, url, n > 2 ? deref(a[2]) : nullptr, nullptr);
        fail("requests.raw: https requires the libcurl-backed requests.request (low-level client is plaintext HTTP/1.1)");
    }
    return doRequestLow(method, url, n > 2 ? deref(a[2]) : nullptr);
}

bool lowConnFromEnv(PEnv *env, std::shared_ptr<piskra_http::Connection> &out) {
    PValue *v = deref(p_env_get(env, "state"));
    if (!v || !p_is_int(v)) return false;
    long long id = p_as_int(v);
    std::lock_guard<std::mutex> l(g_lowMtx);
    auto it = g_lowConns.find(id);
    if (it == g_lowConns.end()) return false;
    out = it->second; return true;
}

// Core of a single request on a persistent connection (used by Connection.request and verbs).
PValue *lowConnDo(PEnv *env, const std::string &method, const std::string &target, PValue *opts) {
    if (!headerToken(method) || method.empty()) fail("Connection: invalid method");
    std::shared_ptr<piskra_http::Connection> conn;
    if (!lowConnFromEnv(env, conn) || !conn || !conn->open) fail("Connection: connection is closed");
    piskra_http::HttpRequest req; req.method = method;
    if (lower(target).rfind("http://", 0) == 0) {
        std::string scheme, host, path; int port;
        if (!piskra_http::parseUrl(target, scheme, host, port, path, nullptr)) fail("Connection: invalid URL");
        req.scheme = scheme; req.host = host; req.port = port; req.path = path;
    } else {
        req.scheme = "http"; req.host = conn->host; req.port = conn->port; req.path = target;
    }
    piskra_http::HttpOptions ho;
    validateLowOptions(opts);
    applyLowOptions(opts, ho, req);
    piskra_http::HttpResponse out; std::string err;
    piskra_http::HttpErr e = piskra_http::sendOn(*conn, req, ho, out, err);
    if (e != piskra_http::HttpErr::None) fail("Connection: " + std::string(piskra_http::errString(e)) + (err.empty() ? "" : (" (" + err + ")")));
    return buildLowResponse(out);
}

PValue *lowConnRequest(PEnv *env, int64_t n, PValue **a) {
    if (n < 2) rawi::fail(P_ERR_TYPE, "Connection.request: expects (method, target[, options])");
    std::string method, target;
    if (!stringValue(a[0], method) || !stringValue(a[1], target)) rawi::fail(P_ERR_TYPE, "Connection.request: method and target must be strings");
    for (char &c : method) c = (char)std::toupper((unsigned char)c);
    return lowConnDo(env, method, target, n > 2 ? deref(a[2]) : nullptr);
}
#define LOW_CONN_VERB(name, verb) \
    PValue *name(PEnv *env, int64_t n, PValue **a) { \
        if (!n) rawi::fail(P_ERR_TYPE, "Connection: expects a target"); \
        std::string target; if (!stringValue(a[0], target)) rawi::fail(P_ERR_TYPE, "Connection: target must be a string"); \
        return lowConnDo(env, verb, target, n > 1 ? deref(a[1]) : nullptr); \
    }
LOW_CONN_VERB(lowConnGet, "GET") LOW_CONN_VERB(lowConnPost, "POST") LOW_CONN_VERB(lowConnPut, "PUT")
LOW_CONN_VERB(lowConnPatch, "PATCH") LOW_CONN_VERB(lowConnDelete, "DELETE") LOW_CONN_VERB(lowConnHead, "HEAD")
LOW_CONN_VERB(lowConnOptions, "OPTIONS")

PValue *lowConnClose(PEnv *env, int64_t, PValue **) {
    PValue *v = deref(p_env_get(env, "state"));
    if (v && p_is_int(v)) {
        long long id = p_as_int(v);
        std::lock_guard<std::mutex> l(g_lowMtx);
        auto it = g_lowConns.find(id);
        if (it != g_lowConns.end()) { piskra_http::releaseConnection(it->second, false); g_lowConns.erase(it); }
    }
    return p_nil();
}
PValue *lowConnIsOpen(PEnv *env, int64_t, PValue **) {
    std::shared_ptr<piskra_http::Connection> c;
    if (lowConnFromEnv(env, c)) return p_bool(c && c->open);
    return p_bool(false);
}
PValue *biConnect(PEnv *, int64_t n, PValue **a) {
    if (n < 1) rawi::fail(P_ERR_TYPE, "requests.connect: expects (host, port[, options])");
    std::string host; if (!stringValue(a[0], host)) rawi::fail(P_ERR_TYPE, "requests.connect: host must be a string");
    PValue *pv = n > 1 ? deref(a[1]) : nullptr;
    if (!pv || !p_is_int(pv)) rawi::fail(P_ERR_TYPE, "requests.connect: port must be an integer");
    long long port = p_as_int(pv);
    if (port <= 0 || port > 65535) fail("requests.connect: invalid port");
    piskra_http::HttpOptions ho;
    PValue *opts = n > 2 ? deref(a[2]) : nullptr;
    if (opts && tagof(opts) == V_MAP) {
        ho.connectTimeoutMs = (int)(intOption(opts, "connectTimeout", 10) * 1000);
        std::string ua = valueString(get(opts, "userAgent")); if (!ua.empty()) ho.userAgent = ua;
        ho.keepAlive = truth(get(opts, "keepAlive"), true);
    }
    piskra_http::HttpErr e; std::string err;
    auto conn = piskra_http::connect(host, (int)port, ho, e, err);
    if (!conn) fail("requests.connect: " + std::string(piskra_http::errString(e)) + (err.empty() ? "" : (" (" + err + ")")));
    long long id; { std::lock_guard<std::mutex> l(g_lowMtx); id = g_lowNextId++; g_lowConns[id] = conn; }
    PValue *m = p_map(); PEnv *env = p_env_new(nullptr);
    p_env_define(env, "state", p_int(id));
    p_index_set_string(m, "request", p_function(lowConnRequest, env, "", 3, 0, 0));
    p_index_set_string(m, "get", p_function(lowConnGet, env, "", 2, 0, 0));
    p_index_set_string(m, "post", p_function(lowConnPost, env, "", 2, 0, 0));
    p_index_set_string(m, "put", p_function(lowConnPut, env, "", 2, 0, 0));
    p_index_set_string(m, "patch", p_function(lowConnPatch, env, "", 2, 0, 0));
    p_index_set_string(m, "delete", p_function(lowConnDelete, env, "", 2, 0, 0));
    p_index_set_string(m, "head", p_function(lowConnHead, env, "", 2, 0, 0));
    p_index_set_string(m, "options", p_function(lowConnOptions, env, "", 2, 0, 0));
    p_index_set_string(m, "close", p_function(lowConnClose, env, "", 0, 0, 0));
    p_index_set_string(m, "isOpen", p_function(lowConnIsOpen, env, "", 0, 0, 0));
    return m;
}
PValue *biPoolStats(PEnv *, int64_t, PValue **) {
    piskra_http::PoolStats s = piskra_http::poolStats();
    PValue *m = p_map();
    p_index_set_string(m, "total", p_int((long long)s.total));
    p_index_set_string(m, "live", p_int((long long)s.live));
    PValue *ph = p_map();
    for (auto &kv : s.perHost) p_index_set_string(ph, kv.first.c_str(), p_int((long long)kv.second));
    p_index_set_string(m, "perHost", ph);
    return m;
}
PValue *biPoolDrain(PEnv *, int64_t, PValue **) {
    piskra_http::poolDrain();
    return p_nil();
}

PValue *biPoolDrain(PEnv *env, int64_t n, PValue **a);
PValue *requests_init(PEnv *env,int64_t,PValue**){
    auto def=[&](const char*n,PFunction f,int64_t ar){p_env_define(env,n,p_function(f,env,"",ar,0,0));};
    def("request",biRequest,3);def("get",biGet,2);def("post",biPost,2);def("put",biPut,2);def("patch",biPatch,2);def("delete",biDelete,2);def("head",biHead,2);def("options",biOptions,2);def("session",biSession,0);
    def("raw",biRaw,3);def("connect",biConnect,2);def("poolStats",biPoolStats,0);def("poolDrain",biPoolDrain,0);return p_nil();
}
}
extern "C" void piskra_register_requests_builtin(void){
    p_module_register("requests","requests",requests_init,"request,get,post,put,patch,delete,head,options,session,raw,connect,poolStats,poolDrain",1);
}
