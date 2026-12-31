// CoreGraphics CGAffineTransform 完整矩阵数学 ABI + CoreFoundation 扩展 C API
// （CFData / CFNumber / CFURL / CFBundle / CFPreferences / CFAbsoluteTime，与 Foundation 零拷贝 Toll-Free Bridging）
#include "bir/darwin.h"
#include "bir/objc.h"
#include "bir/plist.h"

#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

// 与 foundation.cc / network_runloop.cc 保持严格一致的对象内存布局（Toll-Free Bridging）
struct BirDictObj   { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };

struct BirUrlObj {
    ObjcObject hdr;
    std::string raw;
    std::string scheme;
    std::string host;
    uint16_t port = 80;
    std::string path;
};

// ---- Apple 64-bit CoreGraphics 几何与仿射变换 ABI ----
struct CGPoint {
    double x;
    double y;
};

struct CGSize {
    double w;
    double h;
};

struct CGRect {
    CGPoint origin;
    CGSize size;
};

struct CGAffineTransform {
    double a;
    double b;
    double c;
    double d;
    double tx;
    double ty;
};

static_assert(sizeof(CGPoint) == 16, "CGPoint ABI size must be 16 bytes");
static_assert(sizeof(CGSize) == 16, "CGSize ABI size must be 16 bytes");
static_assert(sizeof(CGRect) == 32, "CGRect ABI size must be 32 bytes");
static_assert(sizeof(CGAffineTransform) == 48, "CGAffineTransform ABI size must be 48 bytes");

namespace {

// ---- CoreFoundation 常量定义 ----
constexpr int64_t kCFNumberSInt8Type     = 1;
constexpr int64_t kCFNumberSInt16Type    = 2;
constexpr int64_t kCFNumberSInt32Type    = 3;
constexpr int64_t kCFNumberSInt64Type    = 4;
constexpr int64_t kCFNumberFloat32Type   = 5;
constexpr int64_t kCFNumberFloat64Type   = 6;
constexpr int64_t kCFNumberCharType      = 7;
constexpr int64_t kCFNumberShortType     = 8;
constexpr int64_t kCFNumberIntType       = 9;
constexpr int64_t kCFNumberLongType      = 10;
constexpr int64_t kCFNumberLongLongType  = 11;
constexpr int64_t kCFNumberFloatType     = 12;
constexpr int64_t kCFNumberDoubleType    = 13;
constexpr int64_t kCFNumberCFIndexType   = 14;
constexpr int64_t kCFNumberNSIntegerType = 15;
constexpr int64_t kCFNumberCGFloatType   = 16;

// 2001-01-01 00:00:00 UTC 相对 1970-01-01 00:00:00 UTC 的秒数差
constexpr double kCFAbsoluteTimeEpochOffset = 978307200.0;
const double g_cf_abs_time_since_1970 = kCFAbsoluteTimeEpochOffset;

// Apple CoreGraphics 导出的常量全局矩阵 CGAffineTransformIdentity
const CGAffineTransform g_cg_affine_transform_identity = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};

// CFPreferences 应用域常量
BirStringObj g_pref_current_app_obj{{nullptr, 1000000, 1}, "kCFPreferencesCurrentApplication"};
BirStringObj g_pref_any_app_obj{{nullptr, 1000000, 1}, "kCFPreferencesAnyApplication"};
void* g_pref_current_app_ref = &g_pref_current_app_obj;
void* g_pref_any_app_ref = &g_pref_any_app_obj;

// CFNumber 64 位整数精确值旁路表（在保持 BirNumberObj 布局与 NSNumber 完全兼容的同时保留 64 位整数精度）
std::mutex g_cfnum_mu;
std::unordered_map<const void*, int64_t> g_cfnum_exact_i64;

// CFBundle 缓存（按 runtime_bundle_dir 键控）
std::mutex g_bundle_mu;
std::string g_cached_bundle_dir;
std::string g_cached_bundle_id;
ObjcObject g_fallback_main_bundle{nullptr, 1000000, 0};

// 极端情况下（未初始化 Foundation 时）的 CFPreferences 兜底字典
std::mutex g_fallback_prefs_mu;
std::unordered_map<std::string, void*> g_fallback_prefs;

// ---- 辅助工具 ----
ObjcClass* get_objc_class(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* cf_objc_retain(void* obj) {
    if (!obj) return nullptr;
    auto fn = reinterpret_cast<void* (*)(void*)>(bir_resolve_objc_symbol("objc_retain"));
    return fn ? fn(obj) : obj;
}

void* make_nsstring(const std::string& text) {
    ObjcClass* str_cls = get_objc_class("NSString");
    if (str_cls) {
        auto* s = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
        if (s) {
            s->text = text;
            return s;
        }
    }
    auto* s = new BirStringObj();
    s->hdr.isa = str_cls;
    s->hdr.refcount = 1;
    s->hdr.kind = 1;
    s->text = text;
    return s;
}

bool is_nsstring_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1) return true;
    if (!h->isa) return false;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSString" || c->name == "NSConstantString" || c->name == "NSMutableString") {
            return true;
        }
    }
    return false;
}

bool is_nsnumber_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (!h->isa) return false;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSNumber") return true;
    }
    return false;
}

std::string ascii_lower_str(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        if (ch >= 'A' && ch <= 'Z') out.push_back(static_cast<char>(ch + ('a' - 'A')));
        else out.push_back(static_cast<char>(ch));
    }
    return out;
}

void ensure_pref_const_isa() {
    ObjcClass* str_cls = get_objc_class("NSString");
    if (!str_cls) return;
    if (!g_pref_current_app_obj.hdr.isa) g_pref_current_app_obj.hdr.isa = str_cls;
    if (!g_pref_any_app_obj.hdr.isa) g_pref_any_app_obj.hdr.isa = str_cls;
}

// ============================================================================
// Part 1: Apple CoreGraphics CGAffineTransform 完整数学 ABI
// 采用 Apple 行向量约定：[x' y' 1] = [x y 1] * [ a b 0; c d 0; tx ty 1 ]
// ============================================================================

CGAffineTransform cg_CGAffineTransformMake(double a, double b, double c, double d, double tx, double ty) {
    return CGAffineTransform{a, b, c, d, tx, ty};
}

CGAffineTransform cg_CGAffineTransformMakeTranslation(double tx, double ty) {
    return CGAffineTransform{1.0, 0.0, 0.0, 1.0, tx, ty};
}

CGAffineTransform cg_CGAffineTransformMakeScale(double sx, double sy) {
    return CGAffineTransform{sx, 0.0, 0.0, sy, 0.0, 0.0};
}

CGAffineTransform cg_CGAffineTransformMakeRotation(double angle) {
    const double ca = std::cos(angle);
    const double sa = std::sin(angle);
    return CGAffineTransform{ca, sa, -sa, ca, 0.0, 0.0};
}

CGAffineTransform cg_CGAffineTransformConcat(CGAffineTransform t1, CGAffineTransform t2) {
    return CGAffineTransform{
        t1.a  * t2.a + t1.b  * t2.c,
        t1.a  * t2.b + t1.b  * t2.d,
        t1.c  * t2.a + t1.d  * t2.c,
        t1.c  * t2.b + t1.d  * t2.d,
        t1.tx * t2.a + t1.ty * t2.c + t2.tx,
        t1.tx * t2.b + t1.ty * t2.d + t2.ty,
    };
}

CGAffineTransform cg_CGAffineTransformTranslate(CGAffineTransform t, double tx, double ty) {
    // Apple CoreGraphics: t' = MakeTranslation(tx, ty) * t
    return CGAffineTransform{
        t.a,
        t.b,
        t.c,
        t.d,
        tx * t.a + ty * t.c + t.tx,
        tx * t.b + ty * t.d + t.ty,
    };
}

CGAffineTransform cg_CGAffineTransformScale(CGAffineTransform t, double sx, double sy) {
    // Apple CoreGraphics: t' = MakeScale(sx, sy) * t
    return CGAffineTransform{
        sx * t.a,
        sx * t.b,
        sy * t.c,
        sy * t.d,
        t.tx,
        t.ty,
    };
}

CGAffineTransform cg_CGAffineTransformRotate(CGAffineTransform t, double angle) {
    // Apple CoreGraphics: t' = MakeRotation(angle) * t
    return cg_CGAffineTransformConcat(cg_CGAffineTransformMakeRotation(angle), t);
}

CGAffineTransform cg_CGAffineTransformInvert(CGAffineTransform t) {
    const double det = t.a * t.d - t.b * t.c;
    if (det == 0.0 || !std::isfinite(det)) {
        return t;
    }
    const double inv_det = 1.0 / det;
    if (!std::isfinite(inv_det)) {
        return t;
    }
    return CGAffineTransform{
        t.d * inv_det,
        -t.b * inv_det,
        -t.c * inv_det,
        t.a * inv_det,
        (t.c * t.ty - t.d * t.tx) * inv_det,
        (t.b * t.tx - t.a * t.ty) * inv_det,
    };
}

bool cg_CGAffineTransformEqualToTransform(CGAffineTransform t1, CGAffineTransform t2) {
    return t1.a == t2.a &&
           t1.b == t2.b &&
           t1.c == t2.c &&
           t1.d == t2.d &&
           t1.tx == t2.tx &&
           t1.ty == t2.ty;
}

bool cg_CGAffineTransformIsIdentity(CGAffineTransform t) {
    return cg_CGAffineTransformEqualToTransform(t, g_cg_affine_transform_identity);
}

CGPoint cg_CGPointApplyAffineTransform(CGPoint point, CGAffineTransform t) {
    return CGPoint{
        t.a * point.x + t.c * point.y + t.tx,
        t.b * point.x + t.d * point.y + t.ty,
    };
}

CGSize cg_CGSizeApplyAffineTransform(CGSize size, CGAffineTransform t) {
    return CGSize{
        t.a * size.w + t.c * size.h,
        t.b * size.w + t.d * size.h,
    };
}

CGRect cg_CGRectApplyAffineTransform(CGRect rect, CGAffineTransform t) {
    // 保持 CGRectNull / CGRectInfinite 等无穷原点矩形不变
    if (std::isinf(rect.origin.x) || std::isinf(rect.origin.y)) {
        return rect;
    }
    const CGPoint p0 = cg_CGPointApplyAffineTransform(
        CGPoint{rect.origin.x, rect.origin.y}, t);
    const CGPoint p1 = cg_CGPointApplyAffineTransform(
        CGPoint{rect.origin.x + rect.size.w, rect.origin.y}, t);
    const CGPoint p2 = cg_CGPointApplyAffineTransform(
        CGPoint{rect.origin.x, rect.origin.y + rect.size.h}, t);
    const CGPoint p3 = cg_CGPointApplyAffineTransform(
        CGPoint{rect.origin.x + rect.size.w, rect.origin.y + rect.size.h}, t);

    const double min_x = std::min(std::min(p0.x, p1.x), std::min(p2.x, p3.x));
    const double max_x = std::max(std::max(p0.x, p1.x), std::max(p2.x, p3.x));
    const double min_y = std::min(std::min(p0.y, p1.y), std::min(p2.y, p3.y));
    const double max_y = std::max(std::max(p0.y, p1.y), std::max(p2.y, p3.y));
    return CGRect{CGPoint{min_x, min_y}, CGSize{max_x - min_x, max_y - min_y}};
}

// ============================================================================
// Part 2: CoreFoundation 扩展 C API（与 Foundation Toll-Free Bridging）
// ============================================================================

// ---- CFData <-> NSData ----
void* cf_CFDataCreate(void*, const uint8_t* bytes, int64_t length) {
    if (length < 0) return nullptr;
    const uint64_t ulen = static_cast<uint64_t>(length);
    if (ObjcClass* data_cls = get_objc_class("NSData")) {
        if (void* imp = bir_objc_lookup_imp(data_cls, "dataWithBytes:length:")) {
            return reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(imp)(
                data_cls, "dataWithBytes:length:", bytes, ulen);
        }
    }
    auto* d = new BirDataObj();
    d->hdr.isa = get_objc_class("NSData");
    d->hdr.refcount = 1;
    if (bytes && ulen > 0) {
        d->bytes.assign(bytes, bytes + ulen);
    }
    return d;
}

const uint8_t* cf_CFDataGetBytePtr(const void* data) {
    if (!data) return nullptr;
    void* mut_data = const_cast<void*>(data);
    if (void* imp = bir_objc_lookup_imp(mut_data, "bytes")) {
        return static_cast<const uint8_t*>(
            reinterpret_cast<const void* (*)(void*, const char*)>(imp)(mut_data, "bytes"));
    }
    return static_cast<const BirDataObj*>(data)->bytes.data();
}

int64_t cf_CFDataGetLength(const void* data) {
    if (!data) return 0;
    void* mut_data = const_cast<void*>(data);
    if (void* imp = bir_objc_lookup_imp(mut_data, "length")) {
        return static_cast<int64_t>(
            reinterpret_cast<uint64_t (*)(void*, const char*)>(imp)(mut_data, "length"));
    }
    return static_cast<int64_t>(static_cast<const BirDataObj*>(data)->bytes.size());
}

// ---- CFNumber <-> NSNumber ----
void* cf_CFNumberCreate(void*, int64_t num_type, const void* value_ptr) {
    if (!value_ptr) return nullptr;

    double dval = 0.0;
    bool store_i64 = false;
    int64_t i64_val = 0;

    switch (num_type) {
        case kCFNumberSInt8Type:
        case kCFNumberCharType: {
            int8_t v = 0;
            std::memcpy(&v, value_ptr, sizeof(v));
            dval = static_cast<double>(v);
            i64_val = static_cast<int64_t>(v);
            store_i64 = true;
            break;
        }
        case kCFNumberSInt16Type:
        case kCFNumberShortType: {
            int16_t v = 0;
            std::memcpy(&v, value_ptr, sizeof(v));
            dval = static_cast<double>(v);
            i64_val = static_cast<int64_t>(v);
            store_i64 = true;
            break;
        }
        case kCFNumberSInt32Type:
        case kCFNumberIntType: {
            int32_t v = 0;
            std::memcpy(&v, value_ptr, sizeof(v));
            dval = static_cast<double>(v);
            i64_val = static_cast<int64_t>(v);
            store_i64 = true;
            break;
        }
        case kCFNumberSInt64Type:
        case kCFNumberLongType:
        case kCFNumberLongLongType:
        case kCFNumberCFIndexType:
        case kCFNumberNSIntegerType: {
            int64_t v = 0;
            std::memcpy(&v, value_ptr, sizeof(v));
            dval = static_cast<double>(v);
            i64_val = v;
            store_i64 = true;
            break;
        }
        case kCFNumberFloat32Type:
        case kCFNumberFloatType: {
            float v = 0.0f;
            std::memcpy(&v, value_ptr, sizeof(v));
            dval = static_cast<double>(v);
            break;
        }
        case kCFNumberFloat64Type:
        case kCFNumberDoubleType:
        case kCFNumberCGFloatType: {
            double v = 0.0;
            std::memcpy(&v, value_ptr, sizeof(v));
            dval = v;
            break;
        }
        default:
            return nullptr;
    }

    void* obj = nullptr;
    if (ObjcClass* num_cls = get_objc_class("NSNumber")) {
        if (void* imp = bir_objc_lookup_imp(num_cls, "numberWithDouble:")) {
            obj = reinterpret_cast<void* (*)(void*, const char*, double)>(imp)(
                num_cls, "numberWithDouble:", dval);
        }
    }
    if (!obj) {
        auto* n = new BirNumberObj();
        n->hdr.isa = get_objc_class("NSNumber");
        n->hdr.refcount = 1;
        n->val = dval;
        obj = n;
    }

    {
        std::lock_guard<std::mutex> lk(g_cfnum_mu);
        if (store_i64) {
            g_cfnum_exact_i64[obj] = i64_val;
        } else {
            g_cfnum_exact_i64.erase(obj);
        }
    }
    return obj;
}

uint8_t cf_CFNumberGetValue(const void* number, int64_t num_type, void* value_ptr) {
    if (!number || !value_ptr) return 0;

    double dval = 0.0;
    void* mut_num = const_cast<void*>(number);
    if (void* imp = bir_objc_lookup_imp(mut_num, "doubleValue")) {
        dval = reinterpret_cast<double (*)(void*, const char*)>(imp)(mut_num, "doubleValue");
    } else {
        dval = static_cast<const BirNumberObj*>(number)->val;
    }

    bool has_i64 = false;
    int64_t i64_val = 0;
    {
        std::lock_guard<std::mutex> lk(g_cfnum_mu);
        auto it = g_cfnum_exact_i64.find(number);
        if (it != g_cfnum_exact_i64.end()) {
            has_i64 = true;
            i64_val = it->second;
        }
    }

    switch (num_type) {
        case kCFNumberSInt8Type:
        case kCFNumberCharType: {
            int8_t out = has_i64 ? static_cast<int8_t>(i64_val) : static_cast<int8_t>(dval);
            std::memcpy(value_ptr, &out, sizeof(out));
            return 1;
        }
        case kCFNumberSInt16Type:
        case kCFNumberShortType: {
            int16_t out = has_i64 ? static_cast<int16_t>(i64_val) : static_cast<int16_t>(dval);
            std::memcpy(value_ptr, &out, sizeof(out));
            return 1;
        }
        case kCFNumberSInt32Type:
        case kCFNumberIntType: {
            int32_t out = has_i64 ? static_cast<int32_t>(i64_val) : static_cast<int32_t>(dval);
            std::memcpy(value_ptr, &out, sizeof(out));
            return 1;
        }
        case kCFNumberSInt64Type:
        case kCFNumberLongType:
        case kCFNumberLongLongType:
        case kCFNumberCFIndexType:
        case kCFNumberNSIntegerType: {
            int64_t out = has_i64 ? i64_val : static_cast<int64_t>(dval);
            std::memcpy(value_ptr, &out, sizeof(out));
            return 1;
        }
        case kCFNumberFloat32Type:
        case kCFNumberFloatType: {
            float out = static_cast<float>(dval);
            std::memcpy(value_ptr, &out, sizeof(out));
            return 1;
        }
        case kCFNumberFloat64Type:
        case kCFNumberDoubleType:
        case kCFNumberCGFloatType: {
            double out = dval;
            std::memcpy(value_ptr, &out, sizeof(out));
            return 1;
        }
        default:
            return 0;
    }
}

// ---- CFURL <-> NSURL ----
const void* cf_CFURLGetString(const void* url) {
    if (!url) return nullptr;
    void* mut_url = const_cast<void*>(url);
    if (void* imp = bir_objc_lookup_imp(mut_url, "absoluteString")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(imp)(mut_url, "absoluteString");
    }
    return make_nsstring(static_cast<const BirUrlObj*>(url)->raw);
}

std::string resolve_relative_url(const std::string& raw, const void* base_url) {
    if (!base_url || raw.find("://") != std::string::npos) {
        return raw;
    }
    const void* base_str_obj = cf_CFURLGetString(base_url);
    std::string base = base_str_obj ? nsstring_to_cstr(base_str_obj) : "";
    if (base.empty()) return raw;
    if (raw.empty()) return base;

    if (raw[0] == '/') {
        size_t scheme_pos = base.find("://");
        if (scheme_pos != std::string::npos) {
            size_t path_pos = base.find('/', scheme_pos + 3);
            std::string authority = (path_pos == std::string::npos) ? base : base.substr(0, path_pos);
            return authority + raw;
        }
        return raw;
    }

    size_t last_slash = base.rfind('/');
    size_t scheme_pos = base.find("://");
    size_t min_slash = (scheme_pos != std::string::npos) ? (scheme_pos + 2) : 0;
    if (last_slash != std::string::npos && last_slash > min_slash) {
        return base.substr(0, last_slash + 1) + raw;
    }
    if (base.back() == '/') return base + raw;
    return base + "/" + raw;
}

BirUrlObj* make_fallback_url_obj(const std::string& raw) {
    auto* u = new BirUrlObj();
    u->hdr.isa = get_objc_class("NSURL");
    u->hdr.refcount = 1;
    u->raw = raw;
    size_t sp = u->raw.find("://");
    size_t host_start = 0;
    if (sp != std::string::npos) {
        u->scheme = u->raw.substr(0, sp);
        host_start = sp + 3;
        u->port = (ascii_lower_str(u->scheme) == "https") ? 443 : 80;
    }
    size_t path_delim = u->raw.find_first_of("/?", host_start);
    std::string hostport = (path_delim == std::string::npos)
                               ? u->raw.substr(host_start)
                               : u->raw.substr(host_start, path_delim - host_start);
    if (path_delim == std::string::npos) {
        u->path = "/";
    } else if (u->raw[path_delim] == '?') {
        u->path = "/" + u->raw.substr(path_delim);
    } else {
        u->path = u->raw.substr(path_delim);
    }
    size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        u->host = hostport.substr(0, colon);
        u->port = static_cast<uint16_t>(std::atoi(hostport.substr(colon + 1).c_str()));
    } else {
        u->host = hostport;
    }
    return u;
}

void* cf_CFURLCreateWithString(void*, const void* url_string, const void* base_url) {
    if (!url_string) return nullptr;
    std::string raw = nsstring_to_cstr(url_string);
    std::string full = resolve_relative_url(raw, base_url);

    if (ObjcClass* url_cls = get_objc_class("NSURL")) {
        if (void* imp = bir_objc_lookup_imp(url_cls, "URLWithString:")) {
            void* arg_str = (full == raw && is_nsstring_obj(url_string))
                                ? const_cast<void*>(url_string)
                                : make_nsstring(full);
            return reinterpret_cast<void* (*)(void*, const char*, void*)>(imp)(
                url_cls, "URLWithString:", arg_str);
        }
    }
    return make_fallback_url_obj(full);
}

// ---- CFBundle <-> NSBundle ----
std::string read_bundle_id_from_plist(const std::string& dir) {
    if (dir.empty()) return "";
    std::string plist_path = dir + "/Info.plist";
    std::ifstream ifs(plist_path, std::ios::binary | std::ios::ate);
    if (!ifs) return "";
    std::streamsize sz = ifs.tellg();
    if (sz <= 0 || sz > (16 << 20)) return "";
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), sz)) return "";
    PlistValue pv;
    std::string err;
    if (!parse_plist(buf.data(), buf.size(), pv, err)) return "";
    return pv.get_string("CFBundleIdentifier", "");
}

void* cf_CFBundleGetMainBundle() {
    if (ObjcClass* bundle_cls = get_objc_class("NSBundle")) {
        if (void* imp = bir_objc_lookup_imp(bundle_cls, "mainBundle")) {
            if (void* mb = reinterpret_cast<void* (*)(void*, const char*)>(imp)(bundle_cls, "mainBundle")) {
                return mb;
            }
        }
        if (!g_fallback_main_bundle.isa) {
            g_fallback_main_bundle.isa = bundle_cls;
        }
    }
    return &g_fallback_main_bundle;
}

const void* cf_CFBundleGetIdentifier(void* bundle) {
    if (!bundle) return nullptr;
    if (void* imp = bir_objc_lookup_imp(bundle, "bundleIdentifier")) {
        if (void* id_str = reinterpret_cast<void* (*)(void*, const char*)>(imp)(bundle, "bundleIdentifier")) {
            return id_str;
        }
    }

    const std::string& bdir = runtime_bundle_dir();
    std::string resolved_id;
    {
        std::lock_guard<std::mutex> lk(g_bundle_mu);
        if (!g_cached_bundle_id.empty() && g_cached_bundle_dir == bdir) {
            resolved_id = g_cached_bundle_id;
        } else {
            resolved_id = read_bundle_id_from_plist(bdir);
            if (resolved_id.empty()) {
                resolved_id = read_bundle_id_from_plist(runtime_data_dir());
            }
            if (resolved_id.empty()) {
                const std::string& sp = runtime_space_id();
                if (!sp.empty() && sp != "default") {
                    resolved_id = (sp.find('.') != std::string::npos) ? sp : ("com.berry.app." + sp);
                } else {
                    resolved_id = "com.berry.runtime";
                }
            }
            g_cached_bundle_dir = bdir;
            g_cached_bundle_id = resolved_id;
        }
    }
    return make_nsstring(resolved_id);
}

void* cf_CFBundleCopyBundleURL(void* bundle) {
    if (!bundle) return nullptr;
    std::string path = runtime_bundle_dir();
    if (path.empty()) {
        if (void* imp = bir_objc_lookup_imp(bundle, "bundlePath")) {
            void* pstr = reinterpret_cast<void* (*)(void*, const char*)>(imp)(bundle, "bundlePath");
            if (pstr) path = nsstring_to_cstr(pstr);
        }
    }
    if (path.empty()) {
        path = runtime_data_dir();
    }
    if (path.empty()) {
        path = "/";
    }

    std::string url_str;
    if (path.compare(0, 7, "file://") == 0) {
        url_str = path;
    } else if (path[0] == '/') {
        url_str = "file://" + path;
    } else {
        url_str = "file:///" + path;
    }

    void* ns_url_str = make_nsstring(url_str);
    return cf_CFURLCreateWithString(nullptr, ns_url_str, nullptr);
}

// ---- CFPreferences <-> NSUserDefaults ----
void* get_standard_user_defaults() {
    ObjcClass* ud_cls = get_objc_class("NSUserDefaults");
    if (!ud_cls) return nullptr;
    void* imp = bir_objc_lookup_imp(ud_cls, "standardUserDefaults");
    if (!imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*)>(imp)(ud_cls, "standardUserDefaults");
}

void* cf_CFPreferencesCopyAppValue(const void* key, const void*) {
    if (!key) return nullptr;
    void* ud = get_standard_user_defaults();
    if (ud) {
        void* val = nullptr;
        if (void* imp = bir_objc_lookup_imp(ud, "objectForKey:")) {
            val = reinterpret_cast<void* (*)(void*, const char*, void*)>(imp)(
                ud, "objectForKey:", const_cast<void*>(key));
        } else {
            const auto& kv = static_cast<const BirDictObj*>(ud)->kv;
            auto it = kv.find(nsstring_to_cstr(key));
            if (it != kv.end()) val = it->second;
        }
        return cf_objc_retain(val);
    }

    std::lock_guard<std::mutex> lk(g_fallback_prefs_mu);
    auto it = g_fallback_prefs.find(nsstring_to_cstr(key));
    return (it != g_fallback_prefs.end()) ? cf_objc_retain(it->second) : nullptr;
}

void cf_CFPreferencesSetAppValue(const void* key, const void* value, const void*) {
    if (!key) return;
    void* ud = get_standard_user_defaults();
    if (ud) {
        if (!value) {
            static_cast<BirDictObj*>(ud)->kv.erase(nsstring_to_cstr(key));
            return;
        }
        if (void* imp = bir_objc_lookup_imp(ud, "setObject:forKey:")) {
            reinterpret_cast<void (*)(void*, const char*, void*, void*)>(imp)(
                ud, "setObject:forKey:", const_cast<void*>(value), const_cast<void*>(key));
        } else {
            static_cast<BirDictObj*>(ud)->kv[nsstring_to_cstr(key)] = const_cast<void*>(value);
        }
        return;
    }

    std::lock_guard<std::mutex> lk(g_fallback_prefs_mu);
    std::string k = nsstring_to_cstr(key);
    if (!value) {
        g_fallback_prefs.erase(k);
    } else {
        g_fallback_prefs[k] = const_cast<void*>(value);
    }
}

uint8_t cf_CFPreferencesAppSynchronize(const void*) {
    void* ud = get_standard_user_defaults();
    if (!ud) return 1;

    const auto* dict = static_cast<const BirDictObj*>(ud);
    bool all_strings = true;
    for (const auto& entry : dict->kv) {
        if (entry.second && !is_nsstring_obj(entry.second)) {
            all_strings = false;
            break;
        }
    }

    if (all_strings) {
        if (void* imp = bir_objc_lookup_imp(ud, "synchronize")) {
            int ok = reinterpret_cast<int (*)(void*, const char*)>(imp)(ud, "synchronize");
            return ok ? 1u : 0u;
        }
    }

    // 含非 NSString 值（例如 CFNumber / CFData）时安全落盘，避免对非字符串对象做字符串强转
    const std::string& dd = runtime_data_dir();
    if (dd.empty()) return 1;
    std::string lib_dir = dd + "/Library";
    std::string pref_dir = lib_dir + "/Preferences";
    mkdir(lib_dir.c_str(), 0755);
    mkdir(pref_dir.c_str(), 0755);
    std::ofstream f(pref_dir + "/standard.kv", std::ios::trunc);
    if (!f) return 0;

    for (const auto& entry : dict->kv) {
        if (!entry.second) continue;
        if (is_nsstring_obj(entry.second)) {
            f << entry.first << "=" << nsstring_to_cstr(entry.second) << "\n";
        } else if (is_nsnumber_obj(entry.second)) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g",
                          static_cast<const BirNumberObj*>(entry.second)->val);
            f << entry.first << "=" << buf << "\n";
        }
    }
    return 1;
}

// ---- CFAbsoluteTime ----
double cf_CFAbsoluteTimeGetCurrent() {
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const double unix_sec =
        static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
    return unix_sec - kCFAbsoluteTimeEpochOffset;
}

} // namespace

} // namespace bir

extern "C" void* bir_resolve_cf_ext_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    // ---- CoreGraphics CGAffineTransform ABI ----
    if (std::strcmp(s, "CGAffineTransformIdentity") == 0)
        return const_cast<bir::CGAffineTransform*>(&bir::g_cg_affine_transform_identity);
    if (std::strcmp(s, "CGAffineTransformMake") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformMake);
    if (std::strcmp(s, "CGAffineTransformMakeTranslation") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformMakeTranslation);
    if (std::strcmp(s, "CGAffineTransformMakeScale") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformMakeScale);
    if (std::strcmp(s, "CGAffineTransformMakeRotation") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformMakeRotation);
    if (std::strcmp(s, "CGAffineTransformTranslate") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformTranslate);
    if (std::strcmp(s, "CGAffineTransformScale") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformScale);
    if (std::strcmp(s, "CGAffineTransformRotate") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformRotate);
    if (std::strcmp(s, "CGAffineTransformConcat") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformConcat);
    if (std::strcmp(s, "CGAffineTransformInvert") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformInvert);
    if (std::strcmp(s, "CGAffineTransformIsIdentity") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformIsIdentity);
    if (std::strcmp(s, "CGAffineTransformEqualToTransform") == 0)
        return reinterpret_cast<void*>(bir::cg_CGAffineTransformEqualToTransform);
    if (std::strcmp(s, "CGPointApplyAffineTransform") == 0)
        return reinterpret_cast<void*>(bir::cg_CGPointApplyAffineTransform);
    if (std::strcmp(s, "CGSizeApplyAffineTransform") == 0)
        return reinterpret_cast<void*>(bir::cg_CGSizeApplyAffineTransform);
    if (std::strcmp(s, "CGRectApplyAffineTransform") == 0)
        return reinterpret_cast<void*>(bir::cg_CGRectApplyAffineTransform);

    // ---- CoreFoundation Extended C APIs ----
    if (std::strcmp(s, "CFDataCreate") == 0)
        return reinterpret_cast<void*>(bir::cf_CFDataCreate);
    if (std::strcmp(s, "CFDataGetBytePtr") == 0)
        return reinterpret_cast<void*>(bir::cf_CFDataGetBytePtr);
    if (std::strcmp(s, "CFDataGetLength") == 0)
        return reinterpret_cast<void*>(bir::cf_CFDataGetLength);

    if (std::strcmp(s, "CFNumberCreate") == 0)
        return reinterpret_cast<void*>(bir::cf_CFNumberCreate);
    if (std::strcmp(s, "CFNumberGetValue") == 0)
        return reinterpret_cast<void*>(bir::cf_CFNumberGetValue);

    if (std::strcmp(s, "CFURLCreateWithString") == 0)
        return reinterpret_cast<void*>(bir::cf_CFURLCreateWithString);
    if (std::strcmp(s, "CFURLGetString") == 0)
        return reinterpret_cast<void*>(bir::cf_CFURLGetString);

    if (std::strcmp(s, "CFBundleGetMainBundle") == 0)
        return reinterpret_cast<void*>(bir::cf_CFBundleGetMainBundle);
    if (std::strcmp(s, "CFBundleGetIdentifier") == 0)
        return reinterpret_cast<void*>(bir::cf_CFBundleGetIdentifier);
    if (std::strcmp(s, "CFBundleCopyBundleURL") == 0)
        return reinterpret_cast<void*>(bir::cf_CFBundleCopyBundleURL);

    if (std::strcmp(s, "CFPreferencesCopyAppValue") == 0)
        return reinterpret_cast<void*>(bir::cf_CFPreferencesCopyAppValue);
    if (std::strcmp(s, "CFPreferencesSetAppValue") == 0)
        return reinterpret_cast<void*>(bir::cf_CFPreferencesSetAppValue);
    if (std::strcmp(s, "CFPreferencesAppSynchronize") == 0)
        return reinterpret_cast<void*>(bir::cf_CFPreferencesAppSynchronize);
    if (std::strcmp(s, "kCFPreferencesCurrentApplication") == 0) {
        bir::ensure_pref_const_isa();
        return &bir::g_pref_current_app_ref;
    }
    if (std::strcmp(s, "kCFPreferencesAnyApplication") == 0) {
        bir::ensure_pref_const_isa();
        return &bir::g_pref_any_app_ref;
    }

    if (std::strcmp(s, "CFAbsoluteTimeGetCurrent") == 0)
        return reinterpret_cast<void*>(bir::cf_CFAbsoluteTimeGetCurrent);
    if (std::strcmp(s, "kCFAbsoluteTimeIntervalSince1970") == 0)
        return const_cast<double*>(&bir::g_cf_abs_time_since_1970);

    return nullptr;
}
