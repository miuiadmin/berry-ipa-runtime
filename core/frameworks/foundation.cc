// Foundation 洁净室框架实现（NSString / NSConstantString / NSArray / NSDictionary / NSNumber / NSData /
// NSBundle / NSUserDefaults / NSNotificationCenter / NSLog）
#include "bir/objc.h"

#include <fstream>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

const std::string& runtime_data_dir();
const char* nsstring_to_cstr(const void* obj);
extern ObjcClass g_cf_constant_string_class;

struct BirArrayObj  { ObjcObject hdr; std::vector<void*> items; };
struct BirDictObj   { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };

namespace {

ObjcClass* g_nsstring_cls = nullptr;
ObjcClass* g_nsarray_cls = nullptr;
ObjcClass* g_nsdict_cls = nullptr;
ObjcClass* g_nsnum_cls = nullptr;
ObjcClass* g_nsdata_cls = nullptr;

ObjcObject* g_main_bundle = nullptr;
BirDictObj* g_user_defaults = nullptr;
ObjcObject* g_notif_center = nullptr;

struct NotifObserver { void* target; std::string sel; std::string name; };
std::vector<NotifObserver> g_observers;

void* make_nsstring(const std::string& s) {
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(g_nsstring_cls));
    o->text = s;
    return o;
}

// ---- NSString / NSConstantString ----
void* imp_NSString_withUTF8(void*, const char*, const char* cstr) {
    return make_nsstring(cstr ? cstr : "");
}
const char* imp_NSString_UTF8(void* self, const char*) { return nsstring_to_cstr(self); }
uint64_t imp_NSString_length(void* self, const char*) { return strlen(nsstring_to_cstr(self)); }
int imp_NSString_isEqual(void* self, const char*, void* other) {
    return strcmp(nsstring_to_cstr(self), nsstring_to_cstr(other)) == 0 ? 1 : 0;
}
void* imp_NSString_append(void* self, const char*, void* suffix) {
    return make_nsstring(std::string(nsstring_to_cstr(self)) + nsstring_to_cstr(suffix));
}

// ---- NSArray / NSMutableArray ----
void* imp_NSArray_alloc(void* cls, const char*) {
    auto* a = new BirArrayObj(); a->hdr.isa = static_cast<ObjcClass*>(cls); a->hdr.kind = 4; return a;
}
void* imp_NSArray_array(void* cls, const char*) { return imp_NSArray_alloc(cls, "alloc"); }
void imp_NSArray_add(void* self, const char*, void* obj) {
    if (self && obj) static_cast<BirArrayObj*>(self)->items.push_back(obj);
}
uint64_t imp_NSArray_count(void* self, const char*) {
    return self ? static_cast<BirArrayObj*>(self)->items.size() : 0;
}
void* imp_NSArray_at(void* self, const char*, uint64_t idx) {
    if (!self) return nullptr;
    auto& v = static_cast<BirArrayObj*>(self)->items;
    return (idx < v.size()) ? v[(size_t)idx] : nullptr;
}

// ---- NSDictionary / NSMutableDictionary ----
void* imp_NSDict_alloc(void* cls, const char*) {
    auto* d = new BirDictObj(); d->hdr.isa = static_cast<ObjcClass*>(cls); d->hdr.kind = 5; return d;
}
void* imp_NSDict_dict(void* cls, const char*) { return imp_NSDict_alloc(cls, "alloc"); }
void imp_NSDict_set(void* self, const char*, void* obj, void* key) {
    if (!self || !key) return;
    static_cast<BirDictObj*>(self)->kv[nsstring_to_cstr(key)] = obj;
}
void* imp_NSDict_get(void* self, const char*, void* key) {
    if (!self || !key) return nullptr;
    auto& m = static_cast<BirDictObj*>(self)->kv;
    auto it = m.find(nsstring_to_cstr(key));
    return (it != m.end()) ? it->second : nullptr;
}
uint64_t imp_NSDict_count(void* self, const char*) {
    return self ? static_cast<BirDictObj*>(self)->kv.size() : 0;
}

// ---- NSNumber ----
void* imp_NSNumber_int(void*, const char*, int32_t v) {
    auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = (double)v; return n;
}
void* imp_NSNumber_double(void*, const char*, double v) {
    auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = v; return n;
}
int32_t imp_NSNumber_intVal(void* self, const char*) { return self ? (int32_t)static_cast<BirNumberObj*>(self)->val : 0; }
double  imp_NSNumber_dblVal(void* self, const char*) { return self ? static_cast<BirNumberObj*>(self)->val : 0.0; }

// ---- NSData ----
void* imp_NSData_withBytes(void*, const char*, const void* ptr, uint64_t len) {
    auto* d = new BirDataObj(); d->hdr.isa = g_nsdata_cls;
    if (ptr && len) d->bytes.assign(static_cast<const uint8_t*>(ptr), static_cast<const uint8_t*>(ptr) + len);
    return d;
}
const void* imp_NSData_bytes(void* self, const char*) { return self ? static_cast<BirDataObj*>(self)->bytes.data() : nullptr; }
uint64_t imp_NSData_len(void* self, const char*) { return self ? static_cast<BirDataObj*>(self)->bytes.size() : 0; }

// ---- NSBundle / NSUserDefaults / NSNotificationCenter ----
void* imp_NSBundle_main(void*, const char*) { return g_main_bundle; }
void* imp_NSBundle_path(void*, const char*) { return make_nsstring(runtime_data_dir()); }

std::string ud_store_path() {
    const std::string& dd = runtime_data_dir();
    if (dd.empty()) return "";
    return dd + "/Library/Preferences/standard.kv";
}

void ud_load_from_disk() {
    std::string p = ud_store_path();
    if (p.empty() || !g_user_defaults) return;
    std::ifstream f(p);
    std::string line;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        g_user_defaults->kv[line.substr(0, eq)] = make_nsstring(line.substr(eq + 1));
    }
}

void* imp_NSUD_std(void*, const char*) { return g_user_defaults; }
int   imp_NSUD_sync(void*, const char*) {
    std::string p = ud_store_path();
    if (p.empty() || !g_user_defaults) return 1;
    std::string dir = runtime_data_dir() + "/Library";
    mkdir(dir.c_str(), 0755);
    mkdir((dir + "/Preferences").c_str(), 0755);
    std::ofstream f(p, std::ios::trunc);
    if (!f) return 0;
    for (const auto& kv : g_user_defaults->kv) {
        f << kv.first << "=" << nsstring_to_cstr(kv.second) << "\n";
    }
    return 1;
}

void* imp_NSNC_def(void*, const char*) { return g_notif_center; }
void  imp_NSNC_add(void*, const char*, void* target, const char* sel, void* name, void*) {
    if (target && sel && name) g_observers.push_back({target, sel, nsstring_to_cstr(name)});
}
void  imp_NSNC_post(void*, const char*, void* name, void* obj) {
    if (!name) return;
    std::string nm = nsstring_to_cstr(name);
    for (const auto& ob : g_observers) {
        if (ob.name == nm) {
            if (void* imp = bir_objc_lookup_imp(ob.target, ob.sel.c_str())) {
                reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(ob.target, ob.sel.c_str(), obj);
            }
        }
    }
}

void darwin_NSLog(void* ns_fmt, ...) {
    fprintf(stderr, "[NSLog] %s\n", nsstring_to_cstr(ns_fmt));
    fflush(stderr);
}

} // namespace

void register_foundation_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_nsstring_cls = objc_register_builtin_class("NSString", nsObj);
    objc_add_class_method(g_nsstring_cls, "stringWithUTF8String:", reinterpret_cast<void*>(imp_NSString_withUTF8));
    objc_add_instance_method(g_nsstring_cls, "UTF8String", reinterpret_cast<void*>(imp_NSString_UTF8));
    objc_add_instance_method(g_nsstring_cls, "length", reinterpret_cast<void*>(imp_NSString_length));
    objc_add_instance_method(g_nsstring_cls, "isEqualToString:", reinterpret_cast<void*>(imp_NSString_isEqual));
    objc_add_instance_method(g_nsstring_cls, "stringByAppendingString:", reinterpret_cast<void*>(imp_NSString_append));

    // Xcode __cfstring @"..." 常量类直接继承 NSString
    g_cf_constant_string_class.name = "NSConstantString";
    g_cf_constant_string_class.superclass = g_nsstring_cls;
    g_cf_constant_string_class.hdr.isa = g_nsstring_cls->hdr.isa;
    g_cf_constant_string_class.hdr.refcount = 1000000;
    objc_register_builtin_class("NSConstantString", g_nsstring_cls);

    g_nsarray_cls = objc_register_builtin_class("NSArray", nsObj);
    objc_add_class_method(g_nsarray_cls, "alloc", reinterpret_cast<void*>(imp_NSArray_alloc));
    objc_add_class_method(g_nsarray_cls, "array", reinterpret_cast<void*>(imp_NSArray_array));
    objc_add_instance_method(g_nsarray_cls, "count", reinterpret_cast<void*>(imp_NSArray_count));
    objc_add_instance_method(g_nsarray_cls, "objectAtIndex:", reinterpret_cast<void*>(imp_NSArray_at));
    auto* mutArr = objc_register_builtin_class("NSMutableArray", g_nsarray_cls);
    objc_add_instance_method(mutArr, "addObject:", reinterpret_cast<void*>(imp_NSArray_add));

    g_nsdict_cls = objc_register_builtin_class("NSDictionary", nsObj);
    objc_add_class_method(g_nsdict_cls, "alloc", reinterpret_cast<void*>(imp_NSDict_alloc));
    objc_add_class_method(g_nsdict_cls, "dictionary", reinterpret_cast<void*>(imp_NSDict_dict));
    objc_add_instance_method(g_nsdict_cls, "objectForKey:", reinterpret_cast<void*>(imp_NSDict_get));
    objc_add_instance_method(g_nsdict_cls, "count", reinterpret_cast<void*>(imp_NSDict_count));
    auto* mutDict = objc_register_builtin_class("NSMutableDictionary", g_nsdict_cls);
    objc_add_instance_method(mutDict, "setObject:forKey:", reinterpret_cast<void*>(imp_NSDict_set));

    g_nsnum_cls = objc_register_builtin_class("NSNumber", nsObj);
    objc_add_class_method(g_nsnum_cls, "numberWithInt:", reinterpret_cast<void*>(imp_NSNumber_int));
    objc_add_class_method(g_nsnum_cls, "numberWithBool:", reinterpret_cast<void*>(imp_NSNumber_int));
    objc_add_class_method(g_nsnum_cls, "numberWithDouble:", reinterpret_cast<void*>(imp_NSNumber_double));
    objc_add_instance_method(g_nsnum_cls, "intValue", reinterpret_cast<void*>(imp_NSNumber_intVal));
    objc_add_instance_method(g_nsnum_cls, "boolValue", reinterpret_cast<void*>(imp_NSNumber_intVal));
    objc_add_instance_method(g_nsnum_cls, "doubleValue", reinterpret_cast<void*>(imp_NSNumber_dblVal));

    g_nsdata_cls = objc_register_builtin_class("NSData", nsObj);
    objc_add_class_method(g_nsdata_cls, "dataWithBytes:length:", reinterpret_cast<void*>(imp_NSData_withBytes));
    objc_add_instance_method(g_nsdata_cls, "bytes", reinterpret_cast<void*>(imp_NSData_bytes));
    objc_add_instance_method(g_nsdata_cls, "length", reinterpret_cast<void*>(imp_NSData_len));

    auto* nsBundle = objc_register_builtin_class("NSBundle", nsObj);
    objc_add_class_method(nsBundle, "mainBundle", reinterpret_cast<void*>(imp_NSBundle_main));
    objc_add_instance_method(nsBundle, "bundlePath", reinterpret_cast<void*>(imp_NSBundle_path));
    objc_add_instance_method(nsBundle, "resourcePath", reinterpret_cast<void*>(imp_NSBundle_path));
    g_main_bundle = static_cast<ObjcObject*>(objc_alloc_object(nsBundle));

    auto* nsUD = objc_register_builtin_class("NSUserDefaults", nsObj);
    objc_add_class_method(nsUD, "standardUserDefaults", reinterpret_cast<void*>(imp_NSUD_std));
    objc_add_instance_method(nsUD, "setObject:forKey:", reinterpret_cast<void*>(imp_NSDict_set));
    objc_add_instance_method(nsUD, "objectForKey:", reinterpret_cast<void*>(imp_NSDict_get));
    objc_add_instance_method(nsUD, "stringForKey:", reinterpret_cast<void*>(imp_NSDict_get));
    objc_add_instance_method(nsUD, "synchronize", reinterpret_cast<void*>(imp_NSUD_sync));
    g_user_defaults = new BirDictObj();
    g_user_defaults->hdr.isa = nsUD;
    g_user_defaults->hdr.refcount = 1000000;
    ud_load_from_disk();

    auto* nsNC = objc_register_builtin_class("NSNotificationCenter", nsObj);
    objc_add_class_method(nsNC, "defaultCenter", reinterpret_cast<void*>(imp_NSNC_def));
    objc_add_instance_method(nsNC, "addObserver:selector:name:object:", reinterpret_cast<void*>(imp_NSNC_add));
    objc_add_instance_method(nsNC, "postNotificationName:object:", reinterpret_cast<void*>(imp_NSNC_post));
    g_notif_center = static_cast<ObjcObject*>(objc_alloc_object(nsNC));
}

} // namespace bir

extern "C" void* bir_resolve_foundation_symbol(const char* s) {
    if (strcmp(s, "NSLog") == 0) return reinterpret_cast<void*>(bir::darwin_NSLog);
    return nullptr;
}
