// Foundation 洁净室框架实现（NSString / NSConstantString / NSArray / NSDictionary / NSNumber / NSData /
// NSBundle / NSUserDefaults / NSNotificationCenter / NSLog）
#include "bir/low_alloc.h"
#include "bir/diag.h"
#include "bir/objc.h"

#include "bir/plist.h"
#include "bir/darwin.h"

#include <dirent.h>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <mutex>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {
extern "C" void bir_block_invoke_with_arg(void*, void*);
extern "C" int bir_is_block_ptr(void*);

const std::string& runtime_data_dir();
const char* nsstring_to_cstr(const void* obj);
extern ObjcClass g_cf_constant_string_class;

struct BirArrayObj  { ObjcObject hdr; std::vector<void*> items; };
struct BirDictObj   { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };

namespace {

ObjcClass* g_nsstring_cls = nullptr;

std::string runtime_bundle_root() {
    const std::string& dd = runtime_data_dir();
    const size_t pos = dd.find("/var/mobile/Containers/Data/Application");
    if (pos == std::string::npos) return dd;
    const std::string base = dd.substr(0, pos) + "/var/mobile/Containers/Bundle/Application";
    DIR* d = opendir(base.c_str());
    if (!d) return dd;
    std::string found;
    while (struct dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        const std::string appcontainer = base + "/" + e->d_name;
        DIR* d2 = opendir(appcontainer.c_str());
        if (!d2) continue;
        while (struct dirent* e2 = readdir(d2)) {
            if (e2->d_name[0] == '.') continue;
            std::string n = e2->d_name;
            if (n.size() > 4u && n.compare(n.size() - 4u, 4u, ".app") == 0) {
                found = appcontainer + "/" + n;
                break;
            }
        }
        closedir(d2);
        if (!found.empty()) break;
    }
    closedir(d);
    return found.empty() ? dd : found;
}

ObjcClass* g_nsarray_cls = nullptr;
ObjcClass* g_nsdict_cls = nullptr;
ObjcClass* g_nsnum_cls = nullptr;
ObjcClass* g_nsdata_cls = nullptr;

ObjcObject* g_main_bundle = nullptr;
BirDictObj* g_user_defaults = nullptr;
ObjcObject* g_notif_center = nullptr;
ObjcClass* g_notif_cls = nullptr;

struct NotifObserver {
    void* target = nullptr;
    std::string sel;
    std::string name;
    void* block = nullptr;
    void* token = nullptr;
    bool active = true;
};
std::vector<NotifObserver> g_observers;

struct BirNotificationObj {
    ObjcObject hdr;
    void* name = nullptr;
    void* object = nullptr;
    void* user_info = nullptr;
};
void* imp_Notif_name(void* self, const char*) {
    return self ? static_cast<BirNotificationObj*>(self)->name : nullptr;
}
void* imp_Notif_object(void* self, const char*) {
    return self ? static_cast<BirNotificationObj*>(self)->object : nullptr;
}
void* imp_Notif_userInfo(void* self, const char*) {
    return self ? static_cast<BirNotificationObj*>(self)->user_info : nullptr;
}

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
uint16_t imp_NSString_charAt(void* self, const char*, uint64_t idx) {
    const char* p = self ? nsstring_to_cstr(self) : "";
    if (!p || idx >= strlen(p)) return 0;
    return (uint16_t)(unsigned char)p[idx];
}
int imp_NSString_isEqual(void* self, const char*, void* other) {
    return strcmp(nsstring_to_cstr(self), nsstring_to_cstr(other)) == 0 ? 1 : 0;
}
void* imp_NSString_append(void* self, const char*, void* suffix) {
    return make_nsstring(std::string(nsstring_to_cstr(self)) + nsstring_to_cstr(suffix));
}

// ---- NSArray / NSMutableArray ----
static void diag_arr_elem(const char* where, void* self, void* obj, void* ra) {
    if (!self || !obj) return;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    const uintptr_t top16 = bits >> 48;
    if (top16 != 0u && top16 != 0xb400u) {
        ObjcClass* sc = objc_class_from_pointer(static_cast<ObjcObject*>(self)->isa);
        bir_diag_log(BIR_DIAG_WARN, "arr", "susp where=%s self=%p scls=%s obj=%p top=%llx ra=%p",
                     where, self, sc ? sc->name.c_str() : "?", obj,
                     (unsigned long long)top16, ra);
    }
}
void* imp_NSArray_alloc(void* cls, const char*) {
    auto* a = new BirArrayObj(); a->hdr.isa = static_cast<ObjcClass*>(cls); a->hdr.kind = 4; return a;
}
void* imp_NSArray_array(void* cls, const char*) { return imp_NSArray_alloc(cls, "alloc"); }
void imp_NSArray_add(void* self, const char*, void* obj) {
    if (self && obj) {
        diag_arr_elem("add", self, obj, __builtin_return_address(0));
        objc_rt_retain(obj);
        static_cast<BirArrayObj*>(self)->items.push_back(obj);
    }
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
    auto& m = static_cast<BirDictObj*>(self)->kv;
    std::string k = nsstring_to_cstr(key);
    auto it = m.find(k);
    if (!obj) {
        if (it != m.end()) {
            void* old = it->second;
            m.erase(it);
            if (old) objc_rt_release(old);
        }
        return;
    }
    if (it != m.end() && it->second == obj) return;
    objc_rt_retain(obj);
    if (it != m.end()) {
        void* old = it->second;
        it->second = obj;
        if (old) objc_rt_release(old);
    } else {
        m.emplace(std::move(k), obj);
    }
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

void* plist_to_ns(const bir::PlistValue& v) {
    using K = bir::PlistValue::Kind;
    switch (v.kind) {
        case K::Bool: {
            auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = v.bool_val ? 1.0 : 0.0; return n;
        }
        case K::Int: {
            auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = static_cast<double>(v.int_val); return n;
        }
        case K::Real: {
            auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = v.real_val; return n;
        }
        case K::String: return make_nsstring(v.str_val);
        case K::Data: {
            auto* d = new BirDataObj(); d->hdr.isa = g_nsdata_cls; d->bytes = v.data_val; return d;
        }
        case K::Array: {
            auto* a = new BirArrayObj(); a->hdr.isa = g_nsarray_cls; a->hdr.kind = 4;
            for (const auto& it : v.array_val) if (void* o = plist_to_ns(it)) a->items.push_back(o);
            return a;
        }
        case K::Dict: {
            auto* d = new BirDictObj(); d->hdr.isa = g_nsdict_cls; d->hdr.kind = 5;
            for (const auto& kv : v.dict_val) if (void* o = plist_to_ns(kv.second)) d->kv[kv.first] = o;
            return d;
        }
        case K::Null:
        default: return nullptr;
    }
}
void imp_NSDict_load_plist(void* self, const std::string& path) {
    if (!self || path.empty()) return;
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (buf.empty()) return;
    bir::PlistValue pv{};
    std::string err;
    if (!bir::parse_plist(buf.data(), buf.size(), pv, err)) return;
    if (pv.kind != bir::PlistValue::Kind::Dict) return;
    auto* d = static_cast<BirDictObj*>(self);
    for (const auto& kv : pv.dict_val) {
        if (void* o = plist_to_ns(kv.second)) d->kv[kv.first] = o;
    }
    bir_diag_log(BIR_DIAG_INFO, "nsbundle", "dict load path=%s entries=%zu", path.c_str(), d->kv.size());
}

void* imp_NSDict_initWithContentsOfFile(void* self, const char*, void* path) {
    if (!self) return nullptr;
    if (path) imp_NSDict_load_plist(self, nsstring_to_cstr(path));
    return self;
}

void* imp_NSDict_initWithContentsOfURL(void* self, const char*, void* url) {
    if (!self) return nullptr;
    if (!url) return self;
    std::string path;
    if (void* imp = bir_objc_lookup_imp(url, "path")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
        if (void* ns_path = fn(url, "path")) path = nsstring_to_cstr(ns_path);
    }
    if (path.empty()) {
        if (void* imp = bir_objc_lookup_imp(url, "absoluteString")) {
            auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
            if (void* ns_abs = fn(url, "absoluteString")) path = nsstring_to_cstr(ns_abs);
        }
    }
    imp_NSDict_load_plist(self, path);
    return self;
}

void* imp_NSDict_withContentsOfURL(void* cls, const char*, void* url) {
    void* d = imp_NSDict_alloc(cls, "alloc");
    return imp_NSDict_initWithContentsOfURL(d, "initWithContentsOfURL:", url);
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

// ---- NSData / NSMutableData ----
void* imp_NSData_alloc(void* cls_ptr, const char*) {
    auto* d = new BirDataObj();
    d->hdr.isa = cls_ptr ? static_cast<ObjcClass*>(cls_ptr) : g_nsdata_cls;
    d->hdr.refcount = 1;
    return d;
}
void* imp_NSData_init(void* self, const char*) { return self; }
void* imp_NSData_initWithBytes(void* self, const char*, const void* ptr, uint64_t len) {
    if (!self) return nullptr;
    auto* d = static_cast<BirDataObj*>(self);
    d->bytes.clear();
    if (ptr && len) d->bytes.assign(static_cast<const uint8_t*>(ptr), static_cast<const uint8_t*>(ptr) + len);
    return self;
}
void* imp_NSData_initWithData(void* self, const char*, void* other) {
    if (!self) return nullptr;
    auto* d = static_cast<BirDataObj*>(self);
    d->bytes.clear();
    if (other) d->bytes = static_cast<BirDataObj*>(other)->bytes;
    return self;
}
void* imp_NSData_initWithCapacity(void* self, const char*, uint64_t cap) {
    if (!self) return nullptr;
    auto* d = static_cast<BirDataObj*>(self);
    d->bytes.clear();
    if (cap <= (1u << 28)) d->bytes.reserve(static_cast<size_t>(cap));
    return self;
}
void* imp_NSData_initWithLength(void* self, const char*, uint64_t len) {
    if (!self) return nullptr;
    auto* d = static_cast<BirDataObj*>(self);
    d->bytes.assign(static_cast<size_t>(len), 0u);
    return self;
}
void* imp_NSData_withBytes(void* cls_ptr, const char*, const void* ptr, uint64_t len) {
    auto* d = new BirDataObj();
    d->hdr.isa = cls_ptr ? static_cast<ObjcClass*>(cls_ptr) : g_nsdata_cls;
    d->hdr.refcount = 1;
    if (ptr && len) d->bytes.assign(static_cast<const uint8_t*>(ptr), static_cast<const uint8_t*>(ptr) + len);
    return d;
}
void* imp_NSData_withCapacity(void* cls_ptr, const char*, uint64_t cap) {
    auto* d = new BirDataObj();
    d->hdr.isa = cls_ptr ? static_cast<ObjcClass*>(cls_ptr) : g_nsdata_cls;
    d->hdr.refcount = 1;
    if (cap <= (1u << 28)) d->bytes.reserve(static_cast<size_t>(cap));
    return d;
}
void* imp_NSData_withLength(void* cls_ptr, const char*, uint64_t len) {
    auto* d = new BirDataObj();
    d->hdr.isa = cls_ptr ? static_cast<ObjcClass*>(cls_ptr) : g_nsdata_cls;
    d->hdr.refcount = 1;
    if (len <= (1u << 28)) d->bytes.assign(static_cast<size_t>(len), 0u);
    return d;
}
const void* imp_NSData_bytes(void* self, const char*) { return self ? static_cast<BirDataObj*>(self)->bytes.data() : nullptr; }
void* imp_NSData_mutableBytes(void* self, const char*) { return self ? static_cast<BirDataObj*>(self)->bytes.data() : nullptr; }
uint64_t imp_NSData_len(void* self, const char*) { return self ? static_cast<BirDataObj*>(self)->bytes.size() : 0; }
void imp_NSData_appendBytes(void* self, const char*, const void* ptr, uint64_t len) {
    if (!self || !ptr || !len) return;
    auto* d = static_cast<BirDataObj*>(self);
    if (d->bytes.size() + len > (1u << 28)) return;
    const auto* p = static_cast<const uint8_t*>(ptr);
    d->bytes.insert(d->bytes.end(), p, p + len);
}
void imp_NSData_appendData(void* self, const char*, void* other) {
    if (!self || !other) return;
    auto* d = static_cast<BirDataObj*>(self);
    auto* o = static_cast<BirDataObj*>(other);
    if (d->bytes.size() + o->bytes.size() > (1u << 28)) return;
    d->bytes.insert(d->bytes.end(), o->bytes.begin(), o->bytes.end());
}
void imp_NSData_setLength(void* self, const char*, uint64_t len) {
    if (!self || len > (1u << 28)) return;
    static_cast<BirDataObj*>(self)->bytes.resize(static_cast<size_t>(len), 0u);
}
void imp_NSData_getBytes(void* self, const char*, void* dst, uint64_t len) {
    if (!self || !dst || !len) return;
    auto* d = static_cast<BirDataObj*>(self);
    const size_t n = (len < d->bytes.size()) ? static_cast<size_t>(len) : d->bytes.size();
    memcpy(dst, d->bytes.data(), n);
}
void imp_NSData_getBytesRange(void* self, const char*, void* buf, uint64_t loc, uint64_t len) {
    if (!self || !buf) return;
    const auto& b = static_cast<BirDataObj*>(self)->bytes;
    if (loc >= b.size()) return;
    size_t n = b.size() - (size_t)loc; if (n > len) n = (size_t)len;
    memcpy(buf, b.data() + loc, n);
}
void imp_NSData_replaceBytes(void* self, const char*, uint64_t loc, uint64_t len, const void* src) {
    if (!self || !src || loc > (1u << 28) || len > (1u << 28)) return;
    auto* d = static_cast<BirDataObj*>(self);
    if (loc + len > d->bytes.size()) d->bytes.resize(static_cast<size_t>(loc + len), 0u);
    memcpy(d->bytes.data() + loc, src, static_cast<size_t>(len));
}
void* imp_NSData_subdata(void* self, const char*, uint64_t loc, uint64_t len) {
    auto* d = new BirDataObj();
    d->hdr.isa = g_nsdata_cls;
    d->hdr.refcount = 1;
    if (self) {
        auto* s = static_cast<BirDataObj*>(self);
        if (loc <= s->bytes.size()) {
            const size_t n = (len <= s->bytes.size() - loc) ? static_cast<size_t>(len) : (s->bytes.size() - loc);
            d->bytes.assign(s->bytes.begin() + static_cast<ptrdiff_t>(loc),
                            s->bytes.begin() + static_cast<ptrdiff_t>(loc + n));
        }
    }
    return d;
}

// ---- NSBundle / NSUserDefaults / NSNotificationCenter ----
void* imp_NSBundle_main(void*, const char*) { return g_main_bundle; }
void* imp_NSBundle_bundleWithPath(void*, const char*, void*) {
    ObjcClass* cls = static_cast<ObjcClass*>(objc_get_class("NSBundle"));
    return cls ? objc_alloc_object(cls) : g_main_bundle;
}
void* imp_NSBundle_for_class(void*, const char*, void*) { return g_main_bundle; }
void* imp_NSBundle_path(void*, const char*) { return make_nsstring(runtime_bundle_root()); }
void* imp_NSBundle_bundle_id(void*, const char*) { return make_nsstring("ph.telegra.Telegraph"); }
void* imp_NSBundle_init(void* self, const char*) { return self; }
void* imp_NSBundle_initWithPath(void* self, const char*, void* p) {
    bir_diag_log(BIR_DIAG_WARN, "nsbundle", "initWithPath self=%p path=%s", self, p ? nsstring_to_cstr(p) : "(null)");
    return self;
}
void* imp_NSBundle_pathForResource(void* self, const char*, void* name, void* type) {
    if (!name) return nullptr;
    std::string n = nsstring_to_cstr(name);
    std::string t = type ? nsstring_to_cstr(type) : "";
    std::string dir = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_data_dir();
    if (n.empty()) return nullptr;
    std::string path = dir + "/" + n + (t.empty() ? "" : ("." + t));
    bir_diag_log(BIR_DIAG_WARN, "nsbundle", "pathForResource name=%s type=%s -> %s", n.c_str(), t.c_str(), path.c_str());
    return make_nsstring(path);
}
void* imp_NSBundle_pathForResourceDir(void* self, const char*, void* name, void* type, void* subdir) {
    void* base = imp_NSBundle_pathForResource(self, "pathForResource:ofType:", name, type);
    if (!base) return nullptr;
    if (subdir) {
        std::string p = nsstring_to_cstr(base);
        const char* d = nsstring_to_cstr(subdir);
        if (d && d[0]) {
            p = std::string(d) + "/" + p;
            return make_nsstring(p);
        }
    }
    return base;
}

void* imp_NSBundle_pathForResourceLoc(void* self, const char*, void* name, void* type, void* subdir, void* loc) {
    if (!name) return nullptr;
    const std::string n = nsstring_to_cstr(name);
    const std::string t = type ? nsstring_to_cstr(type) : "";
    const std::string loc_s = loc ? nsstring_to_cstr(loc) : "";
    if (n.empty()) return nullptr;
    const std::string root = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_bundle_root();
    const std::string suffix = n + (t.empty() ? "" : ("." + t));
    std::string dir = root;
    if (subdir) {
        const std::string sd = nsstring_to_cstr(subdir);
        if (!sd.empty()) dir += "/" + sd;
    }
    auto exists = [](const std::string& p) { struct stat st{}; return stat(p.c_str(), &st) == 0; };
    std::string p;
    if (!loc_s.empty()) {
        p = dir + "/" + loc_s + ".lproj/" + suffix;
        if (exists(p)) return make_nsstring(p);
        p = dir + "/" + loc_s + ".lproj/" + n;
        if (exists(p)) return make_nsstring(p);
    }
    p = dir + "/en.lproj/" + suffix;
    if (exists(p)) return make_nsstring(p);
    p = dir + "/" + suffix;
    if (exists(p)) return make_nsstring(p);
    p = dir + "/Base.lproj/" + suffix;
    if (exists(p)) return make_nsstring(p);
    return make_nsstring(dir + "/" + (loc_s.empty() ? std::string("en") : loc_s) + ".lproj/" + suffix);
}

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
    if (!target || !sel || !name) return;
    NotifObserver ob;
    ob.target = target;
    ob.sel = sel;
    ob.name = nsstring_to_cstr(name);
    g_observers.push_back(std::move(ob));
    bir_diag_log(BIR_DIAG_INFO, "notif", "add sel name=%s target=%p sel=%s",
                 nsstring_to_cstr(name), target, sel);
}
void* imp_NSNC_addBlock(void* self, const char*, void* name, void* obj, void* queue, void* block) {
    (void)obj; (void)queue;
    if (!block) return nullptr;
    auto copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    NotifObserver ob;
    ob.name = name ? nsstring_to_cstr(name) : std::string();
    ob.block = copy ? copy(block) : block;
    ObjcClass* token_cls = static_cast<ObjcClass*>(objc_get_class("NSObject"));
    ObjcObject* token = token_cls ? static_cast<ObjcObject*>(objc_alloc_object(token_cls)) : nullptr;
    ob.token = token;
    g_observers.push_back(std::move(ob));
    bir_diag_log(BIR_DIAG_INFO, "notif", "add block self=%p name=%s block=%p token=%p",
                 self, name ? nsstring_to_cstr(name) : "(all)", block, token);
    return token;
}
void imp_NSNC_remove(void*, const char*, void* observer) {
    if (!observer) return;
    for (auto& ob : g_observers) {
        if (ob.token == observer) ob.active = false;
    }
}
void  imp_NSNC_post(void*, const char*, void* name, void* obj) {
    if (!name) return;
    const std::string nm = nsstring_to_cstr(name);
    BirNotificationObj* notif = nullptr;
    if (g_notif_cls) {
        notif = new BirNotificationObj();
        notif->hdr.isa = g_notif_cls;
        notif->name = name;
        notif->object = obj;
        notif->user_info = nullptr;
    }
    std::vector<NotifObserver> snapshot = g_observers;
    for (auto& ob : snapshot) {
        if (!ob.active) continue;
        if (!ob.name.empty() && ob.name != nm) continue;
        if (ob.block) {
            struct RawBlkLog { void* isa; int32_t flags; int32_t res; void* invoke; };
            void* invoke_ptr = ob.block ? static_cast<RawBlkLog*>(ob.block)->invoke : nullptr;
            void* w20 = nullptr; void* w28 = nullptr; void* w18 = nullptr;
            if (ob.block) {
                memcpy(&w18, static_cast<const uint8_t*>(ob.block) + 0x18, 8);
                memcpy(&w20, static_cast<const uint8_t*>(ob.block) + 0x20, 8);
                memcpy(&w28, static_cast<const uint8_t*>(ob.block) + 0x28, 8);
            }
            bir_diag_log(BIR_DIAG_INFO, "notif", "invoke block name=%s block=%p invoke=%p b18=%p b20=%p b28=%p notif=%p",
                         nm.c_str(), ob.block, invoke_ptr, w18, w20, w28, notif);
            bir_block_invoke_with_arg(ob.block, notif);
        } else if (ob.target && !ob.sel.empty()) {
            bir_diag_log(BIR_DIAG_INFO, "notif", "invoke sel name=%s target=%p sel=%s",
                         nm.c_str(), ob.target, ob.sel.c_str());
            if (void* imp = bir_objc_lookup_imp(ob.target, ob.sel.c_str())) {
                reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(
                    ob.target, ob.sel.c_str(), notif ? static_cast<void*>(notif) : obj);
            }
        }
    }
}


// ---- 扩展 NSString / NSArray / NSData / NSBundle / NSObject ----
void* imp_NSString_initUTF8(void* self, const char*, const char* cstr) {
    if (self) static_cast<BirStringObj*>(self)->text = cstr ? cstr : "";
    return self;
}
void* imp_NSString_initCString(void* self, const char*, const char* cstr, int64_t) {
    if (self) static_cast<BirStringObj*>(self)->text = cstr ? cstr : "";
    return self;
}
void* imp_NSString_initData(void* self, const char*, void* ns_data, uint64_t) {
    if (self && ns_data) {
        const auto& b = static_cast<BirDataObj*>(ns_data)->bytes;
        static_cast<BirStringObj*>(self)->text.assign(reinterpret_cast<const char*>(b.data()), b.size());
    }
    return self;
}
void* imp_NSString_initBytes(void* self, const char*, const void* bytes, uint64_t len, uint64_t) {
    if (self) {
        static_cast<BirStringObj*>(self)->text.assign(
            bytes ? static_cast<const char*>(bytes) : "", bytes ? (size_t)len : 0u);
    }
    return self;
}
void* imp_NSString_appendPathComp(void* self, const char*, void* comp) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    std::string b = comp ? nsstring_to_cstr(comp) : "";
    if (!a.empty() && a.back() != '/' && !b.empty() && b.front() != '/') a.push_back('/');
    return make_nsstring(a + b);
}
struct NSRangeVal { uint64_t location; uint64_t length; };
NSRangeVal imp_NSString_rangeOfString(void* self, const char*, void* needle) {
    const std::string a = self ? nsstring_to_cstr(self) : "";
    const std::string b = needle ? nsstring_to_cstr(needle) : "";
    const size_t pos = a.find(b);
    if (pos == std::string::npos) return {0x7FFFFFFFFFFFFFFFULL, 0};
    return {pos, b.size()};
}
void* imp_NSString_substringWithRange(void* self, const char*, uint64_t loc, uint64_t len) {
    const std::string a = self ? nsstring_to_cstr(self) : "";
    if (loc >= a.size()) return make_nsstring("");
    return make_nsstring(a.substr((size_t)loc, (size_t)len));
}
void* imp_NSString_lower(void* self, const char*) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    for (auto& c : a) c = (char)tolower((unsigned char)c);
    return make_nsstring(a);
}
void* imp_NSString_upper(void* self, const char*) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    for (auto& c : a) c = (char)toupper((unsigned char)c);
    return make_nsstring(a);
}
int imp_NSString_hasPrefix(void* self, const char*, void* pre) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    std::string b = pre ? nsstring_to_cstr(pre) : "";
    return a.rfind(b, 0) == 0 ? 1 : 0;
}
int imp_NSString_hasSuffix(void* self, const char*, void* suf) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    std::string b = suf ? nsstring_to_cstr(suf) : "";
    return a.size() >= b.size() && a.compare(a.size()-b.size(), b.size(), b) == 0 ? 1 : 0;
}
void* imp_NSString_stringByReplacing(void* self, const char*, void* target, void* replacement) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    std::string t = target ? nsstring_to_cstr(target) : "";
    std::string r = replacement ? nsstring_to_cstr(replacement) : "";
    if (!t.empty()) {
        size_t pos = 0;
        while ((pos = a.find(t, pos)) != std::string::npos) { a.replace(pos, t.size(), r); pos += r.size(); }
    }
    return make_nsstring(a);
}
void* imp_NSString_components(void* self, const char*, void* sep) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    std::string d = sep ? nsstring_to_cstr(sep) : "";
    void* arr = imp_NSArray_alloc(g_nsarray_cls, "alloc");
    if (!arr) return nullptr;
    auto* out = static_cast<BirArrayObj*>(arr);
    if (d.empty()) { out->items.push_back(make_nsstring(a)); return arr; }
    size_t start = 0;
    while (true) {
        size_t pos = a.find(d, start);
        if (pos == std::string::npos) { out->items.push_back(make_nsstring(a.substr(start))); break; }
        out->items.push_back(make_nsstring(a.substr(start, pos - start)));
        start = pos + d.size();
    }
    return arr;
}
void* imp_NSString_dataUsingEnc(void* self, const char*, uint64_t) {
    std::string a = self ? nsstring_to_cstr(self) : "";
    auto* d = new BirDataObj(); d->hdr.isa = g_nsdata_cls;
    d->bytes.assign(a.begin(), a.end());
    return d;
}
int imp_NSString_writeToFile(void* self, const char*, void* path, int atomically, uint64_t, void**) {
    (void)atomically;
    std::string hp;
    if (!path || !translate_darwin_path(nsstring_to_cstr(path), hp)) return 0;
    std::string a = self ? nsstring_to_cstr(self) : "";
    int fd = open(hp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    ssize_t wr = write(fd, a.data(), a.size());
    close(fd);
    return wr == (ssize_t)a.size() ? 1 : 0;
}

void imp_NSArray_insertObject(void* self, const char*, void* obj, uint64_t idx) {
    if (!self || !obj) return;
    diag_arr_elem("insert", self, obj, __builtin_return_address(0));
    auto& v = static_cast<BirArrayObj*>(self)->items;
    if (idx > v.size()) idx = v.size();
    objc_rt_retain(obj);
    v.insert(v.begin() + (long)idx, obj);
}
void imp_NSArray_removeObjectAtIndex(void* self, const char*, uint64_t idx) {
    if (!self) return;
    auto& v = static_cast<BirArrayObj*>(self)->items;
    if (idx < v.size()) {
        void* old = v[(size_t)idx];
        v.erase(v.begin() + (long)idx);
        if (old) objc_rt_release(old);
    }
}
void imp_NSArray_removeObject(void* self, const char*, void* obj) {
    if (!self) return;
    auto& v = static_cast<BirArrayObj*>(self)->items;
    std::vector<void*> removed;
    for (void* p : v) if (p == obj) removed.push_back(p);
    v.erase(std::remove(v.begin(), v.end(), obj), v.end());
    for (void* p : removed) if (p) objc_rt_release(p);
}
void imp_NSArray_removeAll(void* self, const char*) {
    if (!self) return;
    auto& v = static_cast<BirArrayObj*>(self)->items;
    std::vector<void*> old;
    old.swap(v);
    for (void* p : old) if (p) objc_rt_release(p);
}
void imp_NSArray_sortComparator(void*, const char*, void*) {}
void* imp_NSArray_classWithObjects(void* cls, const char*, void** objs, uint64_t count) {
    void* arr = imp_NSArray_alloc(cls, "alloc");
    if (!arr) return nullptr;
    auto* out = static_cast<BirArrayObj*>(arr);
    for (uint64_t i = 0; i < count && objs; ++i) {
        if (objs[i]) { diag_arr_elem("classWithObjects", arr, objs[i], __builtin_return_address(0)); objc_rt_retain(objs[i]); out->items.push_back(objs[i]); }
    }
    return arr;
}
void* imp_NSArray_initWithArray(void* self, const char*, void* other) {
    if (!self) return nullptr;
    auto* out = static_cast<BirArrayObj*>(self);
    std::vector<void*> old; old.swap(out->items);
    for (void* p : old) if (p) objc_rt_release(p);
    if (other) {
        const auto* src = static_cast<const BirArrayObj*>(other);
        auto* oc = objc_class_from_pointer(static_cast<ObjcObject*>(other)->isa);
        bir_diag_log(BIR_DIAG_INFO, "arr", "initWithArray self=%p other=%p ocls=%s count=%zu",
                     self, other, oc ? oc->name.c_str() : "?", src->items.size());
        for (void* p : src->items) {
            if (p) { diag_arr_elem("initWithArray", self, p, __builtin_return_address(0)); objc_rt_retain(p); out->items.push_back(p); }
        }
    }
    return self;
}
void* imp_NSArray_arrayWithArray(void* cls, const char*, void* other) {
    void* arr = imp_NSArray_alloc(cls, "alloc");
    if (!arr) return nullptr;
    return imp_NSArray_initWithArray(arr, "initWithArray:", other);
}
void imp_NSArray_addObjectsFromArray(void* self, const char*, void* other) {
    if (!self || !other) return;
    auto* out = static_cast<BirArrayObj*>(self);
    const auto* src = static_cast<const BirArrayObj*>(other);
    for (void* p : src->items) {
        if (p) { diag_arr_elem("addObjectsFromArray", self, p, __builtin_return_address(0)); objc_rt_retain(p); out->items.push_back(p); }
    }
}
void* imp_NSDict_classWithObjects(void* cls, const char*, void** objs, void** keys, uint64_t count) {
    void* dict = imp_NSDict_alloc(cls, "alloc");
    if (!dict) return nullptr;
    auto* out = static_cast<BirDictObj*>(dict);
    for (uint64_t i = 0; i < count && objs && keys; ++i) {
        if (objs[i] && keys[i]) {
            objc_rt_retain(objs[i]);
            out->kv[nsstring_to_cstr(keys[i])] = objs[i];
        }
    }
    return dict;
}

void* imp_NSNumber_uint(void*, const char*, uint32_t v) {
    auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = (double)v; return n;
}
void* imp_NSNumber_ll(void*, const char*, int64_t v) {
    auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = (double)v; return n;
}
void* imp_NSNumber_float(void*, const char*, double v) {
    auto* n = new BirNumberObj(); n->hdr.isa = g_nsnum_cls; n->val = v; return n;
}
uint64_t imp_NSNumber_uintVal(void* self, const char*) {
    return self ? (uint64_t)static_cast<BirNumberObj*>(self)->val : 0;
}

void* read_nsdata_file(ObjcClass* cls, const char* guest_path) {
    if (!guest_path) return nullptr;
    std::string hp;
    if (!translate_darwin_path(guest_path, hp)) return nullptr;
    int fd = open(hp.c_str(), O_RDONLY);
    if (fd < 0) return nullptr;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return nullptr; }
    auto* d = new BirDataObj();
    d->hdr.isa = cls ? cls : g_nsdata_cls;
    d->bytes.resize((size_t)st.st_size);
    if (!d->bytes.empty()) {
        size_t off = 0;
        while (off < d->bytes.size()) {
            ssize_t n = read(fd, d->bytes.data() + off, d->bytes.size() - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        d->bytes.resize(off);
    }
    close(fd);
    return d;
}
void* imp_NSData_withContentsOfFile(void* cls, const char*, void* path) {
    return read_nsdata_file(static_cast<ObjcClass*>(cls), path ? nsstring_to_cstr(path) : nullptr);
}
void* imp_NSData_withContentsOfURL(void* cls, const char*, void* url) {
    if (!url) return nullptr;
    std::string p;
    if (void* imp = bir_objc_lookup_imp(url, "path")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
        void* ns = fn(url, "path");
        if (ns) p = nsstring_to_cstr(ns);
    }
    return read_nsdata_file(static_cast<ObjcClass*>(cls), p.c_str());
}
void* imp_NSData_initWithContentsOfFile(void* self, const char*, void* path) {
    if (!self) return nullptr;
    void* d = read_nsdata_file(g_nsdata_cls, path ? nsstring_to_cstr(path) : nullptr);
    if (!d) return nullptr;
    auto* dst = static_cast<BirDataObj*>(self); auto* src = static_cast<BirDataObj*>(d);
    dst->bytes = std::move(src->bytes); delete src;
    return self;
}
int imp_NSData_writeToFile(void* self, const char*, void* path, int atomically) {
    (void)atomically;
    if (!self || !path) return 0;
    std::string hp;
    if (!translate_darwin_path(nsstring_to_cstr(path), hp)) return 0;
    const auto& b = static_cast<BirDataObj*>(self)->bytes;
    int fd = open(hp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    size_t off = 0; bool ok = true;
    while (off < b.size()) {
        ssize_t n = write(fd, b.data() + off, b.size() - off);
        if (n <= 0) { ok = false; break; }
        off += (size_t)n;
    }
    close(fd);
    return ok ? 1 : 0;
}

int imp_NSData_writeToURL(void* self, const char*, void* url, uint64_t options, void* error_out) {
    (void)options; (void)error_out;
    if (!self || !url) return 0;
    std::string path;
    if (void* imp = bir_objc_lookup_imp(url, "path")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
        void* ns = fn(url, "path");
        if (ns) path = nsstring_to_cstr(ns);
    }
    int ok = path.empty() ? 0 : imp_NSData_writeToFile(self, "writeToFile:atomically:", make_nsstring(path), 1);
    bir_diag_log(BIR_DIAG_INFO, "dataio", "writeToURL path=%s ok=%d bytes=%zu", path.c_str(), ok,
                 static_cast<BirDataObj*>(self)->bytes.size());
    return ok;
}

void* make_bundle_url(const std::string& path) {
    ObjcClass* url_cls = static_cast<ObjcClass*>(objc_get_class("NSURL"));
    if (!url_cls) return nullptr;
    void* (*imp)(void*, const char*, void*) = nullptr;
    if (void* raw = bir_objc_lookup_imp(url_cls, "fileURLWithPath:")) {
        imp = reinterpret_cast<void* (*)(void*, const char*, void*)>(raw);
        ObjcClass* arg_cls = g_nsstring_cls;
        (void)arg_cls;
        return imp((void*)url_cls, "fileURLWithPath:", make_nsstring(path));
    }
    return nullptr;
}
void fill_default_info_dict(BirDictObj* d) {
    auto put = [&](const char* key, const std::string& val) {
        if (d->kv.find(key) == d->kv.end()) d->kv[key] = make_nsstring(val);
    };
    put("CFBundleIdentifier", "ph.telegra.Telegraph");
    put("CFBundleName", "Telegram");
    put("CFBundleDisplayName", "Telegram");
    put("CFBundleExecutable", "Telegram");
    put("CFBundleShortVersionString", "11.12.1");
    put("CFBundleVersion", "11.12.1");
    put("CFBundlePackageType", "APPL");
    put("MinimumOSVersion", "12.2");
}
void* imp_NSBundle_infoDictionary(void* self, const char*) {
    void* dict = imp_NSDict_alloc(g_nsdict_cls, "alloc");
    if (!dict) return nullptr;
    std::string root = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_bundle_root();
    std::string plist = root + "/Info.plist";
    imp_NSDict_load_plist(dict, plist);
    auto* d = static_cast<BirDictObj*>(dict);
    fill_default_info_dict(d);
    return dict;
}
void* imp_NSBundle_objectForInfoKey(void* self, const char*, void* key) {
    void* dict = imp_NSBundle_infoDictionary(self, "infoDictionary");
    if (!dict || !key) return nullptr;
    auto& kv = static_cast<BirDictObj*>(dict)->kv;
    auto it = kv.find(nsstring_to_cstr(key));
    return it == kv.end() ? nullptr : it->second;
}
void* imp_NSBundle_bundleURL(void* self, const char*) {
    std::string root = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_bundle_root();
    return make_bundle_url(root);
}
void* imp_NSBundle_executablePath(void* self, const char*) {
    std::string root = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_bundle_root();
    void* exe = imp_NSBundle_objectForInfoKey(self, "objectForInfoDictionaryKey:", make_nsstring("CFBundleExecutable"));
    std::string name = exe ? nsstring_to_cstr(exe) : "Telegram";
    return make_nsstring(root + "/" + name);
}
void* imp_NSBundle_receiptURL(void* self, const char*) {
    (void)self;
    return make_bundle_url("/var/mobile/Containers/Data/Application/00000000-0000-0000-0000-000000000000/StoreKit/receipt");
}
void* imp_NSBundle_privateFrameworksURL(void* self, const char*) {
    std::string root = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_bundle_root();
    return make_bundle_url(root + "/Frameworks");
}
void* imp_NSBundle_builtInPlugInsURL(void* self, const char*) {
    std::string root = self ? nsstring_to_cstr(imp_NSBundle_path(self, "bundlePath")) : runtime_bundle_root();
    return make_bundle_url(root + "/PlugIns");
}

void* imp_NSObject_copy(void* self, const char*) { if (self) objc_rt_retain(self); return self; }
void* imp_NSObject_init(void* self, const char*) { return self; }
int imp_NSObject_isSubclass(void* self_cls, const char*, void* target_cls) {
    ObjcClass* c = objc_class_from_pointer(self_cls);
    ObjcClass* t = objc_class_from_pointer(target_cls);
    if (!c || !t) return 0;
    while (c) { if (c == t) return 1; c = c->superclass; }
    return 0;
}
void* imp_NSObject_instanceMethodForSelector(void* self_cls, const char*, const char* sel) {
    ObjcClass* c = objc_class_from_pointer(self_cls);
    if (!c || !sel) return nullptr;
    while (c) {
        for (const auto& m : c->instance_methods) if (m.sel == sel) return m.imp;
        c = c->superclass;
    }
    return nullptr;
}
void darwin_NSLog(void* ns_fmt, ...) {
    fprintf(stderr, "[NSLog] %s\n", nsstring_to_cstr(ns_fmt));
    fflush(stderr);
}

} // namespace

void register_foundation_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    objc_add_instance_method(nsObj, "init", reinterpret_cast<void*>(imp_NSObject_init));
    objc_add_instance_method(nsObj, "copy", reinterpret_cast<void*>(imp_NSObject_copy));
    objc_add_instance_method(nsObj, "copyWithZone:", reinterpret_cast<void*>(imp_NSObject_copy));
    objc_add_class_method(nsObj, "isSubclassOfClass:", reinterpret_cast<void*>(imp_NSObject_isSubclass));
    objc_add_class_method(nsObj, "instanceMethodForSelector:", reinterpret_cast<void*>(imp_NSObject_instanceMethodForSelector));

    g_nsstring_cls = objc_register_builtin_class("NSString", nsObj);
    objc_add_class_method(g_nsstring_cls, "stringWithUTF8String:", reinterpret_cast<void*>(imp_NSString_withUTF8));
    objc_add_instance_method(g_nsstring_cls, "UTF8String", reinterpret_cast<void*>(imp_NSString_UTF8));
    objc_add_instance_method(g_nsstring_cls, "length", reinterpret_cast<void*>(imp_NSString_length));
    objc_add_instance_method(g_nsstring_cls, "characterAtIndex:", reinterpret_cast<void*>(imp_NSString_charAt));
    objc_add_instance_method(g_nsstring_cls, "isEqualToString:", reinterpret_cast<void*>(imp_NSString_isEqual));
    objc_add_instance_method(g_nsstring_cls, "stringByAppendingString:", reinterpret_cast<void*>(imp_NSString_append));
    objc_add_instance_method(g_nsstring_cls, "init", reinterpret_cast<void*>(imp_NSObject_init));
    objc_add_instance_method(g_nsstring_cls, "initWithUTF8String:", reinterpret_cast<void*>(imp_NSString_initUTF8));
    objc_add_instance_method(g_nsstring_cls, "initWithCString:encoding:", reinterpret_cast<void*>(imp_NSString_initCString));
    objc_add_instance_method(g_nsstring_cls, "initWithBytes:length:encoding:", reinterpret_cast<void*>(imp_NSString_initBytes));
    objc_add_instance_method(g_nsstring_cls, "initWithData:encoding:", reinterpret_cast<void*>(imp_NSString_initData));
    objc_add_instance_method(g_nsstring_cls, "stringByAppendingPathComponent:", reinterpret_cast<void*>(imp_NSString_appendPathComp));
    objc_add_instance_method(g_nsstring_cls, "rangeOfString:", reinterpret_cast<void*>(imp_NSString_rangeOfString));
    objc_add_instance_method(g_nsstring_cls, "substringWithRange:", reinterpret_cast<void*>(imp_NSString_substringWithRange));
    objc_add_instance_method(g_nsstring_cls, "lowercaseString", reinterpret_cast<void*>(imp_NSString_lower));
    objc_add_instance_method(g_nsstring_cls, "uppercaseString", reinterpret_cast<void*>(imp_NSString_upper));
    objc_add_instance_method(g_nsstring_cls, "hasPrefix:", reinterpret_cast<void*>(imp_NSString_hasPrefix));
    objc_add_instance_method(g_nsstring_cls, "hasSuffix:", reinterpret_cast<void*>(imp_NSString_hasSuffix));
    objc_add_instance_method(g_nsstring_cls, "stringByReplacingOccurrencesOfString:withString:", reinterpret_cast<void*>(imp_NSString_stringByReplacing));
    objc_add_instance_method(g_nsstring_cls, "componentsSeparatedByString:", reinterpret_cast<void*>(imp_NSString_components));
    objc_add_instance_method(g_nsstring_cls, "dataUsingEncoding:", reinterpret_cast<void*>(imp_NSString_dataUsingEnc));
    objc_add_instance_method(g_nsstring_cls, "writeToFile:atomically:encoding:error:", reinterpret_cast<void*>(imp_NSString_writeToFile));

    // Xcode __cfstring @"..." 常量类直接继承 NSString
    g_cf_constant_string_class.name = "NSConstantString";
    g_cf_constant_string_class.superclass = g_nsstring_cls;
    g_cf_constant_string_class.hdr.isa = g_nsstring_cls->hdr.isa;
    g_cf_constant_string_class.hdr.refcount = 1000000;
    objc_register_builtin_class("NSConstantString", g_nsstring_cls);

    g_nsarray_cls = objc_register_builtin_class("NSArray", nsObj);
    objc_add_class_method(g_nsarray_cls, "alloc", reinterpret_cast<void*>(imp_NSArray_alloc));
    objc_add_class_method(g_nsarray_cls, "array", reinterpret_cast<void*>(imp_NSArray_array));
    objc_add_class_method(g_nsarray_cls, "arrayWithObjects:count:", reinterpret_cast<void*>(imp_NSArray_classWithObjects));
    objc_add_class_method(g_nsarray_cls, "arrayWithArray:", reinterpret_cast<void*>(imp_NSArray_arrayWithArray));
    objc_add_instance_method(g_nsarray_cls, "initWithArray:", reinterpret_cast<void*>(imp_NSArray_initWithArray));
    objc_add_instance_method(g_nsarray_cls, "count", reinterpret_cast<void*>(imp_NSArray_count));
    objc_add_instance_method(g_nsarray_cls, "objectAtIndex:", reinterpret_cast<void*>(imp_NSArray_at));
    auto* mutArr = objc_register_builtin_class("NSMutableArray", g_nsarray_cls);
    objc_add_instance_method(mutArr, "addObject:", reinterpret_cast<void*>(imp_NSArray_add));
    objc_add_instance_method(mutArr, "addObjectsFromArray:", reinterpret_cast<void*>(imp_NSArray_addObjectsFromArray));
    objc_add_instance_method(mutArr, "insertObject:atIndex:", reinterpret_cast<void*>(imp_NSArray_insertObject));
    objc_add_instance_method(mutArr, "removeObjectAtIndex:", reinterpret_cast<void*>(imp_NSArray_removeObjectAtIndex));
    objc_add_instance_method(mutArr, "removeObject:", reinterpret_cast<void*>(imp_NSArray_removeObject));
    objc_add_instance_method(mutArr, "removeAllObjects", reinterpret_cast<void*>(imp_NSArray_removeAll));
    objc_add_instance_method(mutArr, "sortUsingComparator:", reinterpret_cast<void*>(imp_NSArray_sortComparator));
    objc_add_instance_method(g_nsarray_cls, "objectAtIndexedSubscript:", reinterpret_cast<void*>(imp_NSArray_at));

    g_nsdict_cls = objc_register_builtin_class("NSDictionary", nsObj);
    objc_add_class_method(g_nsdict_cls, "alloc", reinterpret_cast<void*>(imp_NSDict_alloc));
    objc_add_class_method(g_nsdict_cls, "dictionary", reinterpret_cast<void*>(imp_NSDict_dict));
    objc_add_instance_method(g_nsdict_cls, "objectForKey:", reinterpret_cast<void*>(imp_NSDict_get));
    objc_add_instance_method(g_nsdict_cls, "count", reinterpret_cast<void*>(imp_NSDict_count));
    objc_add_instance_method(g_nsdict_cls, "initWithContentsOfURL:", reinterpret_cast<void*>(imp_NSDict_initWithContentsOfURL));
    objc_add_instance_method(g_nsdict_cls, "initWithContentsOfFile:", reinterpret_cast<void*>(imp_NSDict_initWithContentsOfFile));
    objc_add_class_method(g_nsdict_cls, "dictionaryWithContentsOfURL:", reinterpret_cast<void*>(imp_NSDict_withContentsOfURL));
    objc_add_class_method(g_nsdict_cls, "dictionaryWithObjects:forKeys:count:", reinterpret_cast<void*>(imp_NSDict_classWithObjects));
    objc_add_instance_method(g_nsdict_cls, "objectForKeyedSubscript:", reinterpret_cast<void*>(imp_NSDict_get));
    auto* mutDict = objc_register_builtin_class("NSMutableDictionary", g_nsdict_cls);
    objc_add_instance_method(mutDict, "setObject:forKey:", reinterpret_cast<void*>(imp_NSDict_set));
    objc_add_instance_method(mutDict, "setObject:forKeyedSubscript:", reinterpret_cast<void*>(imp_NSDict_set));

    g_nsnum_cls = objc_register_builtin_class("NSNumber", nsObj);
    objc_add_class_method(g_nsnum_cls, "numberWithInt:", reinterpret_cast<void*>(imp_NSNumber_int));
    objc_add_class_method(g_nsnum_cls, "numberWithInteger:", reinterpret_cast<void*>(imp_NSNumber_ll));
    objc_add_class_method(g_nsnum_cls, "numberWithUnsignedLongLong:", reinterpret_cast<void*>(imp_NSNumber_ll));
    objc_add_class_method(g_nsnum_cls, "numberWithLong:", reinterpret_cast<void*>(imp_NSNumber_ll));
    objc_add_class_method(g_nsnum_cls, "numberWithBool:", reinterpret_cast<void*>(imp_NSNumber_int));
    objc_add_class_method(g_nsnum_cls, "numberWithDouble:", reinterpret_cast<void*>(imp_NSNumber_double));
    objc_add_class_method(g_nsnum_cls, "numberWithUnsignedInt:", reinterpret_cast<void*>(imp_NSNumber_uint));
    objc_add_class_method(g_nsnum_cls, "numberWithUnsignedInteger:", reinterpret_cast<void*>(imp_NSNumber_uint));
    objc_add_class_method(g_nsnum_cls, "numberWithLongLong:", reinterpret_cast<void*>(imp_NSNumber_ll));
    objc_add_class_method(g_nsnum_cls, "numberWithFloat:", reinterpret_cast<void*>(imp_NSNumber_float));
    objc_add_instance_method(g_nsnum_cls, "unsignedIntValue", reinterpret_cast<void*>(imp_NSNumber_uintVal));
    objc_add_instance_method(g_nsnum_cls, "unsignedIntegerValue", reinterpret_cast<void*>(imp_NSNumber_uintVal));
    objc_add_instance_method(g_nsnum_cls, "longLongValue", reinterpret_cast<void*>(imp_NSNumber_uintVal));
    objc_add_instance_method(g_nsnum_cls, "floatValue", reinterpret_cast<void*>(imp_NSNumber_dblVal));
    objc_add_instance_method(g_nsnum_cls, "intValue", reinterpret_cast<void*>(imp_NSNumber_intVal));
    objc_add_instance_method(g_nsnum_cls, "boolValue", reinterpret_cast<void*>(imp_NSNumber_intVal));
    objc_add_instance_method(g_nsnum_cls, "doubleValue", reinterpret_cast<void*>(imp_NSNumber_dblVal));

    g_nsdata_cls = objc_register_builtin_class("NSData", nsObj);
    objc_add_class_method(g_nsdata_cls, "alloc", reinterpret_cast<void*>(imp_NSData_alloc));
    objc_add_class_method(g_nsdata_cls, "dataWithBytes:length:", reinterpret_cast<void*>(imp_NSData_withBytes));
    objc_add_class_method(g_nsdata_cls, "dataWithCapacity:", reinterpret_cast<void*>(imp_NSData_withCapacity));
    objc_add_class_method(g_nsdata_cls, "dataWithLength:", reinterpret_cast<void*>(imp_NSData_withLength));
    objc_add_instance_method(g_nsdata_cls, "init", reinterpret_cast<void*>(imp_NSData_init));
    objc_add_instance_method(g_nsdata_cls, "initWithBytes:length:", reinterpret_cast<void*>(imp_NSData_initWithBytes));
    objc_add_instance_method(g_nsdata_cls, "initWithData:", reinterpret_cast<void*>(imp_NSData_initWithData));
    objc_add_instance_method(g_nsdata_cls, "initWithCapacity:", reinterpret_cast<void*>(imp_NSData_initWithCapacity));
    objc_add_instance_method(g_nsdata_cls, "initWithLength:", reinterpret_cast<void*>(imp_NSData_initWithLength));
    objc_add_instance_method(g_nsdata_cls, "bytes", reinterpret_cast<void*>(imp_NSData_bytes));
    objc_add_instance_method(g_nsdata_cls, "mutableBytes", reinterpret_cast<void*>(imp_NSData_mutableBytes));
    objc_add_instance_method(g_nsdata_cls, "length", reinterpret_cast<void*>(imp_NSData_len));
    objc_add_instance_method(g_nsdata_cls, "appendBytes:length:", reinterpret_cast<void*>(imp_NSData_appendBytes));
    objc_add_instance_method(g_nsdata_cls, "appendData:", reinterpret_cast<void*>(imp_NSData_appendData));
    objc_add_instance_method(g_nsdata_cls, "setLength:", reinterpret_cast<void*>(imp_NSData_setLength));
    objc_add_instance_method(g_nsdata_cls, "getBytes:length:", reinterpret_cast<void*>(imp_NSData_getBytes));
    objc_add_instance_method(g_nsdata_cls, "getBytes:range:", reinterpret_cast<void*>(imp_NSData_getBytesRange));
    objc_add_instance_method(g_nsdata_cls, "replaceBytesInRange:withBytes:", reinterpret_cast<void*>(imp_NSData_replaceBytes));
    objc_add_instance_method(g_nsdata_cls, "subdataWithRange:", reinterpret_cast<void*>(imp_NSData_subdata));
    objc_add_class_method(g_nsdata_cls, "dataWithContentsOfFile:", reinterpret_cast<void*>(imp_NSData_withContentsOfFile));
    objc_add_class_method(g_nsdata_cls, "dataWithContentsOfURL:", reinterpret_cast<void*>(imp_NSData_withContentsOfURL));
    objc_add_instance_method(g_nsdata_cls, "initWithContentsOfFile:", reinterpret_cast<void*>(imp_NSData_initWithContentsOfFile));
    objc_add_instance_method(g_nsdata_cls, "writeToFile:atomically:", reinterpret_cast<void*>(imp_NSData_writeToFile));
    objc_add_instance_method(g_nsdata_cls, "writeToURL:options:error:", reinterpret_cast<void*>(imp_NSData_writeToURL));

    auto* nsBundle = objc_register_builtin_class("NSBundle", nsObj);
    objc_add_class_method(nsBundle, "mainBundle", reinterpret_cast<void*>(imp_NSBundle_main));
    objc_add_class_method(nsBundle, "bundleForClass:", reinterpret_cast<void*>(imp_NSBundle_for_class));
    objc_add_class_method(nsBundle, "bundleWithPath:", reinterpret_cast<void*>(imp_NSBundle_bundleWithPath));
    objc_add_instance_method(nsBundle, "bundleIdentifier", reinterpret_cast<void*>(imp_NSBundle_bundle_id));
    objc_add_instance_method(nsBundle, "bundlePath", reinterpret_cast<void*>(imp_NSBundle_path));
    objc_add_instance_method(nsBundle, "resourcePath", reinterpret_cast<void*>(imp_NSBundle_path));
    objc_add_instance_method(nsBundle, "init", reinterpret_cast<void*>(imp_NSBundle_init));
    objc_add_instance_method(nsBundle, "initWithPath:", reinterpret_cast<void*>(imp_NSBundle_initWithPath));
    objc_add_instance_method(nsBundle, "initWithURL:", reinterpret_cast<void*>(imp_NSBundle_initWithPath));
    objc_add_instance_method(nsBundle, "pathForResource:ofType:", reinterpret_cast<void*>(imp_NSBundle_pathForResource));
    objc_add_instance_method(nsBundle, "pathForResource:ofType:inDirectory:", reinterpret_cast<void*>(imp_NSBundle_pathForResourceDir));
    objc_add_instance_method(nsBundle, "pathForResource:ofType:inDirectory:forLocalization:", reinterpret_cast<void*>(imp_NSBundle_pathForResourceLoc));
    objc_add_instance_method(nsBundle, "infoDictionary", reinterpret_cast<void*>(imp_NSBundle_infoDictionary));
    objc_add_instance_method(nsBundle, "objectForInfoDictionaryKey:", reinterpret_cast<void*>(imp_NSBundle_objectForInfoKey));
    objc_add_instance_method(nsBundle, "bundleURL", reinterpret_cast<void*>(imp_NSBundle_bundleURL));
    objc_add_instance_method(nsBundle, "executablePath", reinterpret_cast<void*>(imp_NSBundle_executablePath));
    objc_add_instance_method(nsBundle, "appStoreReceiptURL", reinterpret_cast<void*>(imp_NSBundle_receiptURL));
    objc_add_instance_method(nsBundle, "privateFrameworksURL", reinterpret_cast<void*>(imp_NSBundle_privateFrameworksURL));
    objc_add_instance_method(nsBundle, "builtInPlugInsURL", reinterpret_cast<void*>(imp_NSBundle_builtInPlugInsURL));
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

    g_notif_cls = objc_register_builtin_class("NSNotification", nsObj);
    objc_add_instance_method(g_notif_cls, "name", reinterpret_cast<void*>(imp_Notif_name));
    objc_add_instance_method(g_notif_cls, "object", reinterpret_cast<void*>(imp_Notif_object));
    objc_add_instance_method(g_notif_cls, "userInfo", reinterpret_cast<void*>(imp_Notif_userInfo));

    auto* nsNC = objc_register_builtin_class("NSNotificationCenter", nsObj);
    objc_add_class_method(nsNC, "defaultCenter", reinterpret_cast<void*>(imp_NSNC_def));
    objc_add_instance_method(nsNC, "addObserver:selector:name:object:", reinterpret_cast<void*>(imp_NSNC_add));
    objc_add_instance_method(nsNC, "addObserverForName:object:queue:usingBlock:", reinterpret_cast<void*>(imp_NSNC_addBlock));
    objc_add_instance_method(nsNC, "removeObserver:", reinterpret_cast<void*>(imp_NSNC_remove));
    objc_add_instance_method(nsNC, "postNotificationName:object:", reinterpret_cast<void*>(imp_NSNC_post));
    g_notif_center = static_cast<ObjcObject*>(objc_alloc_object(nsNC));
}

struct BirNSRangeHFA { uint64_t location; uint64_t length; };
struct BirPointHFA { double x; double y; };
struct BirSizeHFA { double width; double height; };
struct BirRectHFA { double x; double y; double width; double height; };

void* fn_NSClassFromString(void* ns_name) {
    if (!ns_name) return nullptr;
    const char* name = nsstring_to_cstr(ns_name);
    if (!name || !name[0]) return nullptr;
    void* cls = objc_get_class(name);
    return cls;
}
void* fn_NSStringFromClass(void* cls) {
    if (!cls) return make_nsstring("(null)");
    if (ObjcClass* c = objc_class_from_pointer(cls)) {
        return make_nsstring(c->name);
    }
    return make_nsstring("");
}
void* fn_NSStringFromSelector(const char* sel) {
    return make_nsstring(sel ? sel : "");
}
const char* fn_NSSelectorFromString(void* ns_name) {
    if (!ns_name) return nullptr;
    const char* name = nsstring_to_cstr(ns_name);
    if (!name) return nullptr;
    using RegSelFn = const char* (*)(const char*);
    auto fn = reinterpret_cast<RegSelFn>(bir_resolve_objc_symbol("sel_registerName"));
    return fn ? fn(name) : name;
}
void* fn_NSAllocateObject(void* cls, uint64_t extra, void* zone) {
    (void)extra; (void)zone;
    if (!cls) return nullptr;
    void* resolved = objc_resolve_raw_class(cls);
    auto* c = static_cast<ObjcClass*>(resolved);
    if (!c) return nullptr;
    return objc_alloc_object(c);
}
void* fn_NSHomeDirectory(void) { return make_nsstring("/var/mobile"); }
void* fn_NSTemporaryDirectory(void) { return make_nsstring("/tmp"); }
void* fn_NSSearchPathForDirectoriesInDomains(uint64_t directory, uint64_t domain, int expand_tilde) {
    (void)domain; (void)expand_tilde;
    const char* path = "/var/mobile/Documents";
    switch (directory) {
        case 5:  path = "/var/mobile/Library"; break;
        case 9:  path = "/var/mobile/Documents"; break;
        case 13: path = "/var/mobile/Library/Caches"; break;
        case 14: path = "/var/mobile/Library/Application Support"; break;
        case 15: path = "/var/mobile/Downloads"; break;
        default: path = "/var/mobile/Documents"; break;
    }
    void* arr = imp_NSArray_alloc(g_nsarray_cls, "alloc");
    if (!arr) return nullptr;
    static_cast<BirArrayObj*>(arr)->items.push_back(make_nsstring(path));
    return arr;
}
BirNSRangeHFA fn_NSIntersectionRange(BirNSRangeHFA a, BirNSRangeHFA b) {
    const uint64_t start = a.location > b.location ? a.location : b.location;
    const uint64_t end_a = a.location + a.length;
    const uint64_t end_b = b.location + b.length;
    const uint64_t end = end_a < end_b ? end_a : end_b;
    if (end <= start) return {0, 0};
    return {start, end - start};
}
void* fn_NSZoneFromPointer(void*) { return nullptr; }
void* fn_NSStringFromCGPoint(BirPointHFA p) {
    char buf[96];
    snprintf(buf, sizeof(buf), "{%g, %g}", p.x, p.y);
    return make_nsstring(buf);
}
void* fn_NSStringFromCGSize(BirSizeHFA s) {
    char buf[96];
    snprintf(buf, sizeof(buf), "{%g, %g}", s.width, s.height);
    return make_nsstring(buf);
}
void* fn_NSStringFromCGRect(BirRectHFA r) {
    char buf[160];
    snprintf(buf, sizeof(buf), "{{%g, %g}, {%g, %g}}", r.x, r.y, r.width, r.height);
    return make_nsstring(buf);
}

void bir_post_notification(const char* name, void* sender) {
    if (!name || !g_notif_center) return;
    imp_NSNC_post(g_notif_center, "postNotificationName:object:", make_nsstring(name), sender);
}


extern "C" bool bir_foundation_cleanup_container(void* obj, uint32_t kind) {
    if (!obj) return false;
    if (kind == 4u) {
        auto* a = static_cast<BirArrayObj*>(obj);
        std::vector<void*> items;
        items.swap(a->items);
        for (void* p : items) if (p) objc_rt_release(p);
        delete a;
        return true;
    }
    if (kind == 5u) {
        auto* d = static_cast<BirDictObj*>(obj);
        for (auto& kv : d->kv) if (kv.second) objc_rt_release(kv.second);
        delete d;
        return true;
    }
    return false;
}

} // namespace bir

extern "C" void* bir_resolve_foundation_symbol(const char* s) {
    if (strcmp(s, "NSLog") == 0) return reinterpret_cast<void*>(bir::darwin_NSLog);
    if (strcmp(s, "NSClassFromString") == 0) return reinterpret_cast<void*>(bir::fn_NSClassFromString);
    if (strcmp(s, "NSStringFromClass") == 0) return reinterpret_cast<void*>(bir::fn_NSStringFromClass);
    if (strcmp(s, "NSStringFromSelector") == 0) return reinterpret_cast<void*>(bir::fn_NSStringFromSelector);
    if (strcmp(s, "NSSelectorFromString") == 0) return reinterpret_cast<void*>(bir::fn_NSSelectorFromString);
    if (strcmp(s, "NSAllocateObject") == 0) return reinterpret_cast<void*>(bir::fn_NSAllocateObject);
    if (strcmp(s, "NSHomeDirectory") == 0) return reinterpret_cast<void*>(bir::fn_NSHomeDirectory);
    if (strcmp(s, "NSTemporaryDirectory") == 0) return reinterpret_cast<void*>(bir::fn_NSTemporaryDirectory);
    if (strcmp(s, "NSSearchPathForDirectoriesInDomains") == 0)
        return reinterpret_cast<void*>(bir::fn_NSSearchPathForDirectoriesInDomains);
    if (strcmp(s, "NSIntersectionRange") == 0) return reinterpret_cast<void*>(bir::fn_NSIntersectionRange);
    if (strcmp(s, "NSZoneFromPointer") == 0) return reinterpret_cast<void*>(bir::fn_NSZoneFromPointer);
    if (strcmp(s, "NSStringFromCGPoint") == 0) return reinterpret_cast<void*>(bir::fn_NSStringFromCGPoint);
    if (strcmp(s, "NSStringFromCGSize") == 0) return reinterpret_cast<void*>(bir::fn_NSStringFromCGSize);
    if (strcmp(s, "NSStringFromCGRect") == 0) return reinterpret_cast<void*>(bir::fn_NSStringFromCGRect);
    return nullptr;
}

extern "C" void* bir_resolve_objc_constant_symbol(const char* s) {
    if (!s || !s[0]) return nullptr;
    if (strstr(s, "NSArray0__")) {
        static void* cell = nullptr;
        if (!cell) {
            bir::ObjcClass* ac = static_cast<bir::ObjcClass*>(bir::objc_get_class("NSMutableArray"));
            if (!ac) ac = static_cast<bir::ObjcClass*>(bir::objc_get_class("NSArray"));
            void* arr = nullptr;
            if (ac) {
                void* imp = bir_objc_lookup_imp(ac, "array");
                if (imp) arr = reinterpret_cast<void* (*)(void*, const char*)>(imp)(ac, "array");
            }
            cell = bir::low_alloc(sizeof(void*), alignof(void*));
            if (cell) *static_cast<void**>(cell) = arr;
        }
        return cell;
    }
    if (strstr(s, "NSDictionary0__")) {
        static void* cell = nullptr;
        if (!cell) {
            bir::ObjcClass* dc = static_cast<bir::ObjcClass*>(bir::objc_get_class("NSMutableDictionary"));
            if (!dc) dc = static_cast<bir::ObjcClass*>(bir::objc_get_class("NSDictionary"));
            void* dict = nullptr;
            if (dc) {
                void* imp = bir_objc_lookup_imp(dc, "dictionary");
                if (imp) dict = reinterpret_cast<void* (*)(void*, const char*)>(imp)(dc, "dictionary");
            }
            cell = bir::low_alloc(sizeof(void*), alignof(void*));
            if (cell) *static_cast<void**>(cell) = dict;
        }
        return cell;
    }
    // UIKit / Foundation 通知名常量（extern NSString * const ...Notification）：
    // 符号地址必须指向一个稳定的全局变量单元，单元内容为 NSString*。
    const size_t slen = strlen(s);
    auto ends_with = [&](const char* suffix) {
        const size_t fl = strlen(suffix);
        return fl <= slen && memcmp(s + slen - fl, suffix, fl) == 0;
    };
    const char* norm = (s[0] == '_' && s[1] != '\0') ? s + 1 : s;
    const bool looks_ns_const =
        (strncmp(norm, "NSURL", 5) == 0) ||
        (strncmp(norm, "NSFile", 6) == 0) ||
        (strcmp(s, "NSDefaultRunLoopMode") == 0) ||
        (strcmp(s, "NSRunLoopCommonModes") == 0) ||
        (strcmp(s, "NSFileSize") == 0) ||
        (strcmp(s, "NSFileCreationDate") == 0) ||
        (strcmp(s, "NSFileModificationDate") == 0) ||
        (strcmp(s, "NSFilePosixPermissions") == 0) ||
        (strcmp(s, "NSFileSystemFreeSize") == 0) ||
        (strcmp(s, "NSFileSystemSize") == 0) ||
        (strncmp(norm, "UIContentSizeCategory", 21) == 0) ||
        (strncmp(norm, "kCA", 3) == 0) ||
        (strncmp(s, "PKPushType", 10) == 0) ||
        ends_with("Notification") || ends_with("UserInfoKey") ||
        ends_with("AttributeName") || ends_with("ErrorKey") ||
        ends_with("Exception") || ends_with("ErrorDomain") ||
        ends_with("DocumentAttribute") || ends_with("DocumentType") ||
        ends_with("DocumentTypeDocumentAttribute") ||
        ends_with("DocumentTypeDocumentOption") ||
        ends_with("AuthenticationMethodDefault") ||
        ends_with("AuthenticationMethodHTTPBasic") ||
        ends_with("AuthenticationMethodHTTPDigest") ||
        ends_with("UbiquitousDocumentsScope") ||
        ends_with("UbiquitousExternalDocumentsScope") ||
        ends_with("DownloadingStatusKey") ||
        ends_with("DownloadingStatusCurrent") ||
        ends_with("ActivityTypeBrowsingWeb") ||
        ends_with("DataWrittenToMemoryStreamKey");
    if (!looks_ns_const) {
        return nullptr;
    }
    static std::mutex mu;
    static std::unordered_map<std::string, void*> cells;
    std::lock_guard<std::mutex> lk(mu);
    auto it = cells.find(s);
    if (it != cells.end()) return it->second;
    void* cell = bir::low_alloc(sizeof(void*), alignof(void*));
    if (!cell) return nullptr;
    std::string value(s);
    if (strcmp(s, "PKPushTypeVoIP") == 0) value = "voip";
    else if (strcmp(s, "PKPushTypeComplication") == 0) value = "complication";
    else if (strcmp(s, "PKPushTypeFileProvider") == 0) value = "fileprovider";
    else if (strcmp(s, "PKPushTypeLiveActivity") == 0) value = "liveactivity";
    else if (strcmp(s, "PKPushTypePushToTalk") == 0) value = "pushtotalk";
    *static_cast<void**>(cell) = bir::make_nsstring(value);
    cells.emplace(s, cell);
    return cell;
}
