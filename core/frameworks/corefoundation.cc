// CoreFoundation 洁净室实现（与 Foundation 零拷贝 Toll-Free Bridging）：
// CFString / CFArray / CFDictionary / CFRetain / CFRelease / CFRunLoop / __CFConstantStringClassReference
#include "bir/objc.h"

#include <stdint.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

struct BirArrayObj { ObjcObject hdr; std::vector<void*> items; };
struct BirDictObj  { ObjcObject hdr; std::unordered_map<std::string, void*> kv; };

// 供 Xcode 编译的 __cfstring 常量字符串静态链接
ObjcClass g_cf_constant_string_class{};

namespace {

void* g_default_allocator = reinterpret_cast<void*>(0x1);
void* g_main_runloop = reinterpret_cast<void*>(0x2);

const char* cf_str_cstr(const void* s) {
    if (!s) return "";
    auto* h = static_cast<const ObjcObject*>(s);
    if (h->isa == &g_cf_constant_string_class || (h->isa && h->isa->name == "NSConstantString")) {
        struct AppleConstStr { void* isa; uint64_t flags; const char* data; uint64_t len; };
        auto* cs = static_cast<const AppleConstStr*>(s);
        return cs->data ? cs->data : "";
    }
    return static_cast<const BirStringObj*>(s)->text.c_str();
}

void* cf_CFStringCreateWithCString(void*, const char* cstr, uint32_t) {
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    auto* cls = getCls ? static_cast<ObjcClass*>(getCls("NSString")) : nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (o) o->text = cstr ? cstr : "";
    return o;
}

const char* cf_CFStringGetCStringPtr(const void* str, uint32_t) { return cf_str_cstr(str); }
int64_t cf_CFStringGetLength(const void* str) { return (int64_t)strlen(cf_str_cstr(str)); }

int64_t cf_CFStringCompare(const void* a, const void* b, uint64_t) {
    int c = strcmp(cf_str_cstr(a), cf_str_cstr(b));
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

void* cf_CFArrayCreate(void*, const void** values, int64_t count, const void*) {
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    auto* cls = getCls ? static_cast<ObjcClass*>(getCls("NSArray")) : nullptr;
    auto* arr = new BirArrayObj();
    arr->hdr.isa = cls;
    arr->hdr.kind = 4;
    for (int64_t i = 0; i < count && values; i++) arr->items.push_back(const_cast<void*>(values[i]));
    return arr;
}

int64_t cf_CFArrayGetCount(const void* a) {
    return a ? (int64_t)static_cast<const BirArrayObj*>(a)->items.size() : 0;
}

const void* cf_CFArrayGetValueAtIndex(const void* a, int64_t idx) {
    if (!a || idx < 0) return nullptr;
    const auto& v = static_cast<const BirArrayObj*>(a)->items;
    return ((size_t)idx < v.size()) ? v[(size_t)idx] : nullptr;
}

void* cf_CFDictionaryCreateMutable(void*, int64_t, const void*, const void*) {
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    auto* cls = getCls ? static_cast<ObjcClass*>(getCls("NSMutableDictionary")) : nullptr;
    auto* d = new BirDictObj();
    d->hdr.isa = cls;
    d->hdr.kind = 5;
    return d;
}

void cf_CFDictionarySetValue(void* dict, const void* key, const void* val) {
    if (!dict || !key) return;
    static_cast<BirDictObj*>(dict)->kv[cf_str_cstr(key)] = const_cast<void*>(val);
}

const void* cf_CFDictionaryGetValue(const void* dict, const void* key) {
    if (!dict || !key) return nullptr;
    const auto& m = static_cast<const BirDictObj*>(dict)->kv;
    auto it = m.find(cf_str_cstr(key));
    return (it != m.end()) ? it->second : nullptr;
}

void* cf_CFRetain(void* obj) {
    auto fn = reinterpret_cast<void* (*)(void*)>(bir_resolve_objc_symbol("objc_retain"));
    return fn ? fn(obj) : obj;
}

void cf_CFRelease(void* obj) {
    auto fn = reinterpret_cast<void (*)(void*)>(bir_resolve_objc_symbol("objc_release"));
    if (fn) fn(obj);
}

void* cf_CFRunLoopGetMain() { return g_main_runloop; }

} // namespace

const char* nsstring_to_cstr(const void* obj) { return cf_str_cstr(obj); }

} // namespace bir

extern "C" void* bir_resolve_cf_symbol(const char* s) {
    if (strcmp(s, "kCFAllocatorDefault") == 0) return &bir::g_default_allocator;
    if (strcmp(s, "_CFConstantStringClassReference") == 0 ||
        strcmp(s, "__CFConstantStringClassReference") == 0) return &bir::g_cf_constant_string_class;
    if (strcmp(s, "CFStringCreateWithCString") == 0) return reinterpret_cast<void*>(bir::cf_CFStringCreateWithCString);
    if (strcmp(s, "CFStringGetCStringPtr") == 0) return reinterpret_cast<void*>(bir::cf_CFStringGetCStringPtr);
    if (strcmp(s, "CFStringGetLength") == 0) return reinterpret_cast<void*>(bir::cf_CFStringGetLength);
    if (strcmp(s, "CFStringCompare") == 0) return reinterpret_cast<void*>(bir::cf_CFStringCompare);
    if (strcmp(s, "CFArrayCreate") == 0) return reinterpret_cast<void*>(bir::cf_CFArrayCreate);
    if (strcmp(s, "CFArrayGetCount") == 0) return reinterpret_cast<void*>(bir::cf_CFArrayGetCount);
    if (strcmp(s, "CFArrayGetValueAtIndex") == 0) return reinterpret_cast<void*>(bir::cf_CFArrayGetValueAtIndex);
    if (strcmp(s, "CFDictionaryCreateMutable") == 0) return reinterpret_cast<void*>(bir::cf_CFDictionaryCreateMutable);
    if (strcmp(s, "CFDictionarySetValue") == 0) return reinterpret_cast<void*>(bir::cf_CFDictionarySetValue);
    if (strcmp(s, "CFDictionaryGetValue") == 0) return reinterpret_cast<void*>(bir::cf_CFDictionaryGetValue);
    if (strcmp(s, "CFRetain") == 0) return reinterpret_cast<void*>(bir::cf_CFRetain);
    if (strcmp(s, "CFRelease") == 0) return reinterpret_cast<void*>(bir::cf_CFRelease);
    if (strcmp(s, "CFRunLoopGetMain") == 0 || strcmp(s, "CFRunLoopGetCurrent") == 0)
        return reinterpret_cast<void*>(bir::cf_CFRunLoopGetMain);
    return nullptr;
}
