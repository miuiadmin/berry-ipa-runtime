// CoreFoundation + Foundation 洁净室实现（NSString / NSBundle / NSLog）
#include "bir/objc.h"
#include <stdio.h>
#include <string.h>

namespace bir {
namespace {

void* imp_NSString_withUTF8(void* cls, const char*, const char* cstr) {
    auto* s = static_cast<BirStringObj*>(objc_alloc_object(static_cast<ObjcClass*>(cls)));
    s->text = cstr ? cstr : "";
    return s;
}
const char* imp_NSString_UTF8(void* self, const char*) {
    return self ? static_cast<BirStringObj*>(self)->text.c_str() : "";
}
uint64_t imp_NSString_length(void* self, const char*) {
    return self ? static_cast<BirStringObj*>(self)->text.size() : 0;
}

void darwin_NSLog(void* ns_fmt, ...) {
    const char* txt = ns_fmt ? static_cast<BirStringObj*>(ns_fmt)->text.c_str() : "(null)";
    fprintf(stderr, "[NSLog] %s\n", txt);
    fflush(stderr);
}

} // namespace

void register_foundation_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* nsStr = objc_register_builtin_class("NSString", nsObj);
    objc_add_class_method(nsStr, "stringWithUTF8String:", reinterpret_cast<void*>(imp_NSString_withUTF8));
    objc_add_instance_method(nsStr, "UTF8String", reinterpret_cast<void*>(imp_NSString_UTF8));
    objc_add_instance_method(nsStr, "length", reinterpret_cast<void*>(imp_NSString_length));
}

} // namespace bir

extern "C" void* bir_resolve_foundation_symbol(const char* s) {
    if (strcmp(s, "NSLog") == 0) return reinterpret_cast<void*>(bir::darwin_NSLog);
    return nullptr;
}
