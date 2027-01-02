// Foundation 扩展模块：NSFileManager（沙箱路径映射）、NSJSONSerialization（纯 C++20 双向 JSON）、
// NSDate 与 NSError。
#include "bir/darwin.h"
#include "bir/diag.h"
#include "bir/objc.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

struct BirArrayObj  { ObjcObject hdr; std::vector<void*> items; };
struct BirDictObj   { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };
struct BirDateObj   { ObjcObject hdr; double unix_sec = 0.0; };
struct BirErrorObj  { ObjcObject hdr; std::string domain; int64_t code = 0; };

namespace {

ObjcObject* g_default_fm = nullptr;
ObjcClass* g_date_cls = nullptr;
ObjcClass* g_err_cls = nullptr;

void* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? fn(name) : nullptr;
}

void* make_str(const std::string& s) {
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(static_cast<ObjcClass*>(get_cls("NSString"))));
    if (o) o->text = s;
    return o;
}

void* make_num(double v) {
    auto* n = new BirNumberObj();
    n->hdr.isa = static_cast<ObjcClass*>(get_cls("NSNumber"));
    n->val = v;
    return n;
}

// ---- NSFileManager（所有路径经 translate_darwin_path 沙箱化）----
void* imp_FM_default(void*, const char*) { return g_default_fm; }

int imp_FM_exists(void*, const char*, void* ns_path) {
    std::string hp;
    if (!translate_darwin_path(nsstring_to_cstr(ns_path), hp)) return 0;
    return access(hp.c_str(), F_OK) == 0 ? 1 : 0;
}

int imp_FM_mkdir(void*, const char*, void* ns_path, int withIntermediates, void*, void**) {
    std::string hp;
    const char* gp = ns_path ? nsstring_to_cstr(ns_path) : "(null)";
    if (!translate_darwin_path(gp, hp)) {
        bir_diag_log(BIR_DIAG_WARN, "fm", "mkdir path=%s translate fail", gp ? gp : "(null)");
        return 0;
    }
    bir_diag_log(BIR_DIAG_INFO, "fm", "mkdir path=%s host=%s", gp ? gp : "(null)", hp.c_str());
    if (withIntermediates) {
        for (size_t i = 1; i < hp.size(); i++) {
            if (hp[i] == '/') {
                hp[i] = '\0';
                mkdir(hp.c_str(), 0755);
                hp[i] = '/';
            }
        }
    }
    return (mkdir(hp.c_str(), 0755) == 0 || access(hp.c_str(), F_OK) == 0) ? 1 : 0;
}

int imp_FM_remove(void*, const char*, void* ns_path, void**) {
    std::string hp;
    if (!translate_darwin_path(nsstring_to_cstr(ns_path), hp)) return 0;
    if (unlink(hp.c_str()) != 0) rmdir(hp.c_str());
    // 临时文件清理语义：目标不存在也按成功处理，避免上层进入错误抛出路径。
    return 1;
}

void* imp_FM_contents(void*, const char*, void* ns_path) {
    std::string hp;
    if (!translate_darwin_path(nsstring_to_cstr(ns_path), hp)) return nullptr;
    int fd = open(hp.c_str(), O_RDONLY);
    if (fd < 0) return nullptr;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return nullptr; }
    auto* d = new BirDataObj();
    d->hdr.isa = static_cast<ObjcClass*>(get_cls("NSData"));
    d->bytes.resize((size_t)st.st_size);
    if (!d->bytes.empty()) (void)read(fd, d->bytes.data(), d->bytes.size());
    close(fd);
    return d;
}

std::string url_path_of(void* url) {
    if (!url) return "";
    if (void* imp = bir_objc_lookup_imp(url, "path")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
        if (void* ns = fn(url, "path")) return nsstring_to_cstr(ns);
    }
    return "";
}
void* make_file_url(const std::string& path) {
    ObjcClass* url_cls = static_cast<ObjcClass*>(get_cls("NSURL"));
    if (!url_cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(url_cls, "fileURLWithPath:")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*, void*)>(imp);
        return fn(url_cls, "fileURLWithPath:", make_str(path));
    }
    return nullptr;
}
void* imp_FM_containerURL(void*, const char*, void* group) {
    std::string g = group ? nsstring_to_cstr(group) : "group.ph.telegra.Telegraph";
    std::string path = runtime_data_dir() + "/Shared/AppGroup/" + g;
    std::string hp;
    if (translate_darwin_path(path.c_str(), hp)) {
        for (size_t i = 1; i < hp.size(); i++) {
            if (hp[i] == '/') { hp[i] = '\0'; mkdir(hp.c_str(), 0755); hp[i] = '/'; }
        }
        mkdir(hp.c_str(), 0755);
    }
    return make_file_url(path);
}
int imp_FM_createDirURL(void*, const char*, void* url, int withIntermediates, void* attrs, void** errp) {
    (void)attrs;
    std::string p = url_path_of(url);
    if (p.empty()) { if (errp) *errp = nullptr; return 0; }
    return imp_FM_mkdir(nullptr, "", make_str(p), withIntermediates, nullptr, errp);
}
void* imp_FM_contentsOfDirURL(void*, const char*, void* url, void* props, uint64_t opts, void** errp) {
    (void)props; (void)opts;
    if (errp) *errp = nullptr;
    std::string p = url_path_of(url);
    std::string hp;
    if (p.empty() || !translate_darwin_path(p.c_str(), hp)) return nullptr;
    DIR* d = opendir(hp.c_str());
    if (!d) return nullptr;
    ObjcClass* arr_cls = static_cast<ObjcClass*>(get_cls("NSMutableArray"));
    void* arr = nullptr;
    if (arr_cls) {
        if (void* imp = bir_objc_lookup_imp(arr_cls, "alloc")) {
            auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
            arr = fn(arr_cls, "alloc");
        }
    }
    void* add_imp = arr ? bir_objc_lookup_imp(arr, "addObject:") : nullptr;
    while (struct dirent* e = readdir(d)) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        std::string child = p;
        if (child.empty() || child.back() != '/') child.push_back('/');
        child += e->d_name;
        void* u = make_file_url(child);
        if (u && arr && add_imp) {
            reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp)(arr, "addObject:", u);
        }
    }
    closedir(d);
    return arr;
}
void* imp_FM_urlForDirectory(void*, const char*, uint64_t dir, uint64_t domain, int create) {
    (void)dir; (void)domain; (void)create;
    return make_file_url(runtime_data_dir());
}

// ---- NSJSONSerialization（纯 C++20 递归下降解析 + 序列化）----
struct JsonParser {
    const char* s;
    size_t len;
    size_t p = 0;

    void skip() { while (p < len && isspace((unsigned char)s[p])) p++; }

    bool parse_str(std::string& out) {
        skip();
        if (p >= len || s[p] != '"') return false;
        p++;
        out.clear();
        while (p < len && s[p] != '"') {
            if (s[p] == '\\' && p + 1 < len) {
                char c = s[++p];
                if (c == 'n') out.push_back('\n');
                else if (c == 't') out.push_back('\t');
                else if (c == 'r') out.push_back('\r');
                else out.push_back(c);
            } else {
                out.push_back(s[p]);
            }
            p++;
        }
        if (p >= len || s[p] != '"') return false;
        p++;
        return true;
    }

    void* parse_val(int depth) {
        if (depth > 32) return nullptr;
        skip();
        if (p >= len) return nullptr;
        char c = s[p];
        if (c == '"') {
            std::string str;
            return parse_str(str) ? make_str(str) : nullptr;
        }
        if (c == '{') {
            p++;
            auto* d = new BirDictObj();
            d->hdr.isa = static_cast<ObjcClass*>(get_cls("NSMutableDictionary"));
            d->hdr.kind = 5;
            skip();
            if (p < len && s[p] == '}') { p++; return d; }
            while (p < len) {
                std::string k;
                if (!parse_str(k)) break;
                skip();
                if (p >= len || s[p] != ':') break;
                p++;
                void* v = parse_val(depth + 1);
                d->kv[k] = v;
                skip();
                if (p < len && s[p] == ',') { p++; continue; }
                if (p < len && s[p] == '}') { p++; break; }
                break;
            }
            return d;
        }
        if (c == '[') {
            p++;
            auto* a = new BirArrayObj();
            a->hdr.isa = static_cast<ObjcClass*>(get_cls("NSMutableArray"));
            a->hdr.kind = 4;
            skip();
            if (p < len && s[p] == ']') { p++; return a; }
            while (p < len) {
                void* v = parse_val(depth + 1);
                if (v) a->items.push_back(v);
                skip();
                if (p < len && s[p] == ',') { p++; continue; }
                if (p < len && s[p] == ']') { p++; break; }
                break;
            }
            return a;
        }
        if (c == 't' && p + 4 <= len && memcmp(s + p, "true", 4) == 0) { p += 4; return make_num(1.0); }
        if (c == 'f' && p + 5 <= len && memcmp(s + p, "false", 5) == 0) { p += 5; return make_num(0.0); }
        if (c == 'n' && p + 4 <= len && memcmp(s + p, "null", 4) == 0) { p += 4; return nullptr; }
        if (c == '-' || isdigit((unsigned char)c)) {
            char* endp = nullptr;
            double v = strtod(s + p, &endp);
            if (endp && endp > s + p) { p = (size_t)(endp - s); return make_num(v); }
        }
        return nullptr;
    }
};

void serialize_json(void* obj, std::string& out) {
    if (!obj) { out += "null"; return; }
    auto* h = static_cast<ObjcObject*>(obj);
    if (!h->isa) { out += "null"; return; }
    const std::string& cn = h->isa->name;
    if (cn == "NSString" || cn == "NSConstantString") {
        out.push_back('"');
        for (const char* p = nsstring_to_cstr(obj); *p; p++) {
            if (*p == '"' || *p == '\\') out.push_back('\\');
            out.push_back(*p);
        }
        out.push_back('"');
    } else if (cn == "NSNumber") {
        char buf[64];
        snprintf(buf, sizeof(buf), "%.15g", static_cast<BirNumberObj*>(obj)->val);
        out += buf;
    } else if (cn == "NSArray" || cn == "NSMutableArray") {
        out.push_back('[');
        const auto& v = static_cast<BirArrayObj*>(obj)->items;
        for (size_t i = 0; i < v.size(); i++) {
            if (i) out.push_back(',');
            serialize_json(v[i], out);
        }
        out.push_back(']');
    } else if (cn == "NSDictionary" || cn == "NSMutableDictionary") {
        out.push_back('{');
        bool first = true;
        for (const auto& kv : static_cast<BirDictObj*>(obj)->kv) {
            if (!first) out.push_back(',');
            first = false;
            out.push_back('"'); out += kv.first; out += "\":";
            serialize_json(kv.second, out);
        }
        out.push_back('}');
    } else {
        out += "null";
    }
}

void* imp_JSON_parse(void*, const char*, void* ns_data, uint64_t, void**) {
    if (!ns_data) return nullptr;
    const auto& b = static_cast<BirDataObj*>(ns_data)->bytes;
    JsonParser jp{reinterpret_cast<const char*>(b.data()), b.size(), 0};
    return jp.parse_val(0);
}

void* imp_JSON_dump(void*, const char*, void* obj, uint64_t, void**) {
    std::string out;
    serialize_json(obj, out);
    auto* d = new BirDataObj();
    d->hdr.isa = static_cast<ObjcClass*>(get_cls("NSData"));
    d->bytes.assign(out.begin(), out.end());
    return d;
}

// ---- NSDate / NSError ----
void* imp_NSDate_now(void*, const char*) {
    auto* d = new BirDateObj();
    d->hdr.isa = g_date_cls;
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    d->unix_sec = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    return d;
}
double imp_NSDate_1970(void* self, const char*) { return self ? static_cast<BirDateObj*>(self)->unix_sec : 0.0; }
double imp_NSDate_ref(void* self, const char*) { return self ? (static_cast<BirDateObj*>(self)->unix_sec - 978307200.0) : 0.0; }

void* imp_NSError_make(void*, const char*, void* domain, int64_t code, void*) {
    auto* e = new BirErrorObj();
    e->hdr.isa = g_err_cls;
    e->domain = nsstring_to_cstr(domain);
    e->code = code;
    return e;
}
void*   imp_NSError_domain(void* self, const char*) { return make_str(self ? static_cast<BirErrorObj*>(self)->domain : ""); }
int64_t imp_NSError_code(void* self, const char*) { return self ? static_cast<BirErrorObj*>(self)->code : 0; }

} // namespace

void register_foundation_ext_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    auto* fm = objc_register_builtin_class("NSFileManager", nsObj);
    objc_add_class_method(fm, "defaultManager", reinterpret_cast<void*>(imp_FM_default));
    objc_add_instance_method(fm, "fileExistsAtPath:", reinterpret_cast<void*>(imp_FM_exists));
    objc_add_instance_method(fm, "createDirectoryAtPath:withIntermediateDirectories:attributes:error:",
                             reinterpret_cast<void*>(imp_FM_mkdir));
    objc_add_instance_method(fm, "removeItemAtPath:error:", reinterpret_cast<void*>(imp_FM_remove));
    objc_add_instance_method(fm, "contentsAtPath:", reinterpret_cast<void*>(imp_FM_contents));
    objc_add_instance_method(fm, "containerURLForSecurityApplicationGroupIdentifier:", reinterpret_cast<void*>(imp_FM_containerURL));
    objc_add_instance_method(fm, "createDirectoryAtURL:withIntermediateDirectories:attributes:error:", reinterpret_cast<void*>(imp_FM_createDirURL));
    objc_add_instance_method(fm, "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:", reinterpret_cast<void*>(imp_FM_contentsOfDirURL));
    objc_add_instance_method(fm, "URLForDirectory:inDomain:appropriateForURL:create:error:", reinterpret_cast<void*>(imp_FM_urlForDirectory));
    g_default_fm = static_cast<ObjcObject*>(objc_alloc_object(fm));

    auto* js = objc_register_builtin_class("NSJSONSerialization", nsObj);
    objc_add_class_method(js, "JSONObjectWithData:options:error:", reinterpret_cast<void*>(imp_JSON_parse));
    objc_add_class_method(js, "dataWithJSONObject:options:error:", reinterpret_cast<void*>(imp_JSON_dump));

    g_date_cls = objc_register_builtin_class("NSDate", nsObj);
    objc_add_class_method(g_date_cls, "date", reinterpret_cast<void*>(imp_NSDate_now));
    objc_add_instance_method(g_date_cls, "timeIntervalSince1970", reinterpret_cast<void*>(imp_NSDate_1970));
    objc_add_instance_method(g_date_cls, "timeIntervalSinceReferenceDate", reinterpret_cast<void*>(imp_NSDate_ref));

    g_err_cls = objc_register_builtin_class("NSError", nsObj);
    objc_add_class_method(g_err_cls, "errorWithDomain:code:userInfo:", reinterpret_cast<void*>(imp_NSError_make));
    objc_add_instance_method(g_err_cls, "domain", reinterpret_cast<void*>(imp_NSError_domain));
    objc_add_instance_method(g_err_cls, "code", reinterpret_cast<void*>(imp_NSError_code));
}

} // namespace bir
