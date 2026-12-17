// High-performance JSON module powered by yyjson (vendored, MIT licensed).
#include "piskra_dynamic.h"
#include "raw_internal.h"
#include "vendor/yyjson/yyjson.h"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
using rawi::deref;
[[noreturn]] void jsonFail(const char *msg) { rawi::fail(P_ERR_IO, msg); }

bool getText(PValue *v, std::string &s) {
    v = deref(v);
    if (!v || tagof(v) != V_STRING) return false;
    s.assign(v->as.string.data, (size_t)v->as.string.len);
    return true;
}
PValue *arg(PValue **a, int64_t n, int64_t i) { return i < n ? deref(a[i]) : nullptr; }
bool option(PValue *opts, const char *key) {
    opts = deref(opts);
    if (!opts || tagof(opts) != V_MAP) return false;
    PValue *v = deref(p_map_get_string_unlocked(opts, key));
    return v && ((tagof(v) == V_BOOL && v->as.boolean) || (p_is_int(v) && p_as_int(v)));
}
int readFlags(PValue *opts) {
    int f = 0;
    if (option(opts, "allowComments")) f |= YYJSON_READ_ALLOW_COMMENTS;
    if (option(opts, "allowTrailingCommas")) f |= YYJSON_READ_ALLOW_TRAILING_COMMAS;
    if (option(opts, "allowInfAndNan")) f |= YYJSON_READ_ALLOW_INF_AND_NAN;
    return f;
}
std::string errorText(const yyjson_read_err &e) {
    std::string s = "json.parse: ";
    s += e.msg ? e.msg : "invalid JSON";
    s += " at byte ";
    s += std::to_string(e.pos);
    return s;
}
PValue *convert(yyjson_val *v, int depth) {
    if (depth > 512) return nullptr;
    switch (yyjson_get_type(v)) {
        case YYJSON_TYPE_NULL: return p_nil();
        case YYJSON_TYPE_BOOL: return p_bool(yyjson_get_bool(v));
        case YYJSON_TYPE_NUM:
            if (yyjson_is_sint(v)) return p_int((long long)yyjson_get_sint(v));
            if (yyjson_is_uint(v)) {
                uint64_t u = yyjson_get_uint(v);
                if (u <= (uint64_t)INT64_MAX) return p_int((long long)u);
                return p_float((double)u);
            }
            return p_float(yyjson_get_real(v));
        case YYJSON_TYPE_STR:
            return p_string_len(yyjson_get_str(v), (int64_t)yyjson_get_len(v));
        case YYJSON_TYPE_ARR: {
            PValue *list = p_list();
            yyjson_arr_iter it = yyjson_arr_iter_with(v);
            yyjson_val *item;
            while ((item = yyjson_arr_iter_next(&it))) {
                PValue *child = convert(item, depth + 1);
                if (!child) return nullptr;
                p_list_add(list, child);
            }
            return list;
        }
        case YYJSON_TYPE_OBJ: {
            PValue *map = p_map();
            yyjson_obj_iter it = yyjson_obj_iter_with(v);
            yyjson_val *key;
            while ((key = yyjson_obj_iter_next(&it))) {
                yyjson_val *value = yyjson_obj_iter_get_val(key);
                PValue *pv = convert(value, depth + 1);
                if (!pv) return nullptr;
                p_index_set_string(map, yyjson_get_str(key), pv);
            }
            p_map_make_record_sealed(map); /* attach a hidden class for fast field access; parsed records are immutable */
            return map;
        }
        default: jsonFail("json.parse: unsupported JSON value");
    }
}

struct Writer {
    yyjson_mut_doc *doc;
    std::unordered_set<PValue *> active;
    int depth = 0;
    yyjson_mut_val *value(PValue *input) {
        if (++depth > 512) { --depth; return nullptr; }
        PValue *v = deref(input);
        yyjson_mut_val *out = nullptr;
        if (!v || tagof(v) == V_NIL) out = yyjson_mut_null(doc);
        else switch (tagof(v)) {
            case V_BOOL: out = yyjson_mut_bool(doc, v->as.boolean != 0); break;
            case V_INT: out = yyjson_mut_int(doc, p_as_int(v)); break;
            case V_FLOAT:
                if (!std::isfinite(v->as.real)) out = yyjson_mut_null(doc);
                else out = yyjson_mut_real(doc, v->as.real);
                break;
            case V_STRING: out = yyjson_mut_strncpy(doc, v->as.string.data, (size_t)v->as.string.len); break;
            case V_LIST: {
                if (!active.insert(v).second) { --depth; return nullptr; }
                out = yyjson_mut_arr(doc);
                size_t len = v->as.list.len;
                for (size_t i = 0; out && i < len; i++) {
                    yyjson_mut_val *child;
                    if(v->as.list.storageKind==P_LIST_INT)child=yyjson_mut_int(doc,v->as.list.intItems[i]);
                    else if(v->as.list.storageKind==P_LIST_BOOL)child=yyjson_mut_bool(doc,((int8_t*)v->as.list.intItems)[i]!=0);
                    else if(v->as.list.storageKind==P_LIST_FLOAT)child=yyjson_mut_real(doc,((double*)v->as.list.intItems)[i]);
                    else child=value(v->as.list.items[i]);
                    if (!child || !yyjson_mut_arr_add_val(out, child)) out = nullptr;
                }
                active.erase(v);
                break;
            }
            case V_MAP: {
                if (!active.insert(v).second) { --depth; return nullptr; }
                out = yyjson_mut_obj(doc);
                for (Entry *e = v->as.map.first; out && e; e = e->next) {
                    PValue *k = deref(e->keyValue);
                    if (!k || tagof(k) != V_STRING) { out = nullptr; break; }
                    yyjson_mut_val *key = yyjson_mut_strncpy(doc, k->as.string.data, (size_t)k->as.string.len);
                    yyjson_mut_val *child = value(e->value);
                    if (!key || !child || !yyjson_mut_obj_add(out, key, child)) out = nullptr;
                }
                active.erase(v);
                break;
            }
            default: break;
        }
        --depth;
        return out;
    }
};

PValue *bi_parse(PEnv *, int64_t n, PValue **a) {
    std::string text;
    if (!n || !getText(a[0], text)) rawi::fail(P_ERR_TYPE, "json.parse: expects (text[, options])");
    yyjson_read_err err{};
    /* getText copied the Piskra string: yyjson may safely unescape in place
       without changing the caller's mutable string or allocating a second DOM
       input buffer. The copy stays alive through materialization below. */
    yyjson_doc *doc = yyjson_read_opts(text.data(), text.size(), readFlags(arg(a,n,1)) | YYJSON_READ_INSITU, nullptr, &err);
    if (!doc) jsonFail(errorText(err).c_str());
    PValue *result = convert(yyjson_doc_get_root(doc), 0);
    yyjson_doc_free(doc);
    if (!result) jsonFail("json.parse: nesting exceeds Piskra limit (512)");
    return result;
}
PValue *bi_validate(PEnv *, int64_t n, PValue **a) {
    std::string text;
    if (!n || !getText(a[0], text)) rawi::fail(P_ERR_TYPE, "json.validate: expects text");
    yyjson_read_err err{};
    yyjson_doc *doc = yyjson_read_opts(text.data(), text.size(), 0, nullptr, &err);
    if (!doc) return p_bool(0);
    yyjson_doc_free(doc);
    return p_bool(1);
}
unsigned writeFlags(PValue *opts) {
    unsigned f = 0;
    if (opts && tagof(deref(opts)) == V_BOOL) {
        if (deref(opts)->as.boolean) f |= YYJSON_WRITE_PRETTY_TWO_SPACES;
    } else if (opts && tagof(deref(opts)) == V_MAP) {
        if (option(opts, "pretty")) f |= YYJSON_WRITE_PRETTY_TWO_SPACES;
        if (option(opts, "escapeUnicode")) f |= YYJSON_WRITE_ESCAPE_UNICODE;
        if (option(opts, "newline")) f |= YYJSON_WRITE_NEWLINE_AT_END;
    }
    return f;
}
PValue *serialize(PValue *v, PValue *opts, const char *fn) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
    if (!doc) jsonFail("json.stringify: out of memory");
    Writer writer{doc};
    yyjson_mut_val *root = writer.value(v);
    if (!root) { yyjson_mut_doc_free(doc); jsonFail("json.stringify: unsupported value, non-string map key, cycle, or nesting too deep"); }
    yyjson_mut_doc_set_root(doc, root);
    size_t len = 0;
    yyjson_write_err err{};
    char *buf = yyjson_mut_write_opts(doc, writeFlags(opts), nullptr, &len, &err);
    yyjson_mut_doc_free(doc);
    if (!buf) { std::string msg = std::string("json.") + fn + ": " + (err.msg ? err.msg : "serialization failed"); jsonFail(msg.c_str()); }
    PValue *ret = p_string_len(buf, (int64_t)len);
    free(buf);
    return ret;
}
PValue *bi_stringify(PEnv *, int64_t n, PValue **a) {
    if (!n) rawi::fail(P_ERR_TYPE, "json.stringify: expects (value[, options])");
    return serialize(a[0], arg(a,n,1), "stringify");
}
PValue *bi_minify(PEnv *, int64_t n, PValue **a) {
    std::string text;
    if (!n || !getText(a[0], text)) rawi::fail(P_ERR_TYPE, "json.minify: expects (text[, options])");
    yyjson_read_err re{};
    yyjson_doc *doc = yyjson_read_opts(text.data(), text.size(), readFlags(arg(a,n,1)), nullptr, &re);
    if (!doc) jsonFail(errorText(re).c_str());
    size_t len = 0; yyjson_write_err we{};
    char *buf = yyjson_write_opts(doc, YYJSON_WRITE_NOFLAG, nullptr, &len, &we);
    yyjson_doc_free(doc);
    if (!buf) jsonFail("json.minify: serialization failed");
    PValue *out = p_string_len(buf, (int64_t)len); free(buf); return out;
}
PValue *bi_pretty(PEnv *, int64_t n, PValue **a) {
    std::string text;
    if (!n || !getText(a[0], text)) rawi::fail(P_ERR_TYPE, "json.pretty: expects JSON text");
    yyjson_read_err re{};
    yyjson_doc *doc = yyjson_read_opts(text.data(), text.size(), 0, nullptr, &re);
    if (!doc) jsonFail(errorText(re).c_str());
    size_t len = 0; yyjson_write_err we{};
    char *buf = yyjson_write_opts(doc, YYJSON_WRITE_PRETTY_TWO_SPACES, nullptr, &len, &we);
    yyjson_doc_free(doc);
    if (!buf) jsonFail("json.pretty: serialization failed");
    PValue *out = p_string_len(buf, (int64_t)len); free(buf); return out;
}
const char *valueType(PValue *v) {
    v = deref(v);
    if (!v || tagof(v) == V_NIL) return "null";
    switch (tagof(v)) {
        case V_BOOL: return "boolean";
        case V_INT: case V_FLOAT: return "number";
        case V_STRING: return "string";
        case V_LIST: return "array";
        case V_MAP: return "object";
        default: return "unsupported";
    }
}
PValue *bi_typeOf(PEnv *, int64_t n, PValue **a) {
    if (!n) rawi::fail(P_ERR_TYPE, "json.typeOf: expects a value");
    return rawi::makeStr(valueType(a[0]));
}
PValue *bi_isObject(PEnv *, int64_t n, PValue **a) {
    return p_bool(n && deref(a[0]) && tagof(deref(a[0])) == V_MAP);
}
PValue *bi_isArray(PEnv *, int64_t n, PValue **a) {
    return p_bool(n && deref(a[0]) && tagof(deref(a[0])) == V_LIST);
}
PValue *json_init(PEnv *env, int64_t, PValue **) {
    auto def = [&](const char *name, PFunction fn, int64_t arity) { p_env_define(env, name, p_function(fn, env, "", arity, 0, 0)); };
    def("parse", bi_parse, 2);
    def("stringify", bi_stringify, 2);
    def("validate", bi_validate, 1);
    def("minify", bi_minify, 2);
    def("pretty", bi_pretty, 1);
    def("typeOf", bi_typeOf, 1);
    def("isObject", bi_isObject, 1);
    def("isArray", bi_isArray, 1);
    return p_nil();
}
}
extern "C" void piskra_register_json_builtin(void) {
    p_module_register("json", "json", json_init,
        "parse,stringify,validate,minify,pretty,typeOf,isObject,isArray", 1);
}
