// Metal -> Vulkan 1.3 桥接模块骨架（MTLCreateSystemDefaultDevice / MTLCommandQueue）
#include "bir/objc.h"
#include <string.h>

namespace bir {
namespace {

ObjcClass* g_mtl_dev_cls = nullptr;

void* darwin_MTLCreateSystemDefaultDevice() {
    return g_mtl_dev_cls ? objc_alloc_object(g_mtl_dev_cls) : nullptr;
}

} // namespace

void register_metal_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    g_mtl_dev_cls = objc_register_builtin_class("BIRMTLDevice", nsObj);
    objc_register_builtin_class("BIRMTLCommandQueue", nsObj);
}

} // namespace bir

extern "C" void* bir_resolve_metal_symbol(const char* s) {
    if (strcmp(s, "MTLCreateSystemDefaultDevice") == 0) return reinterpret_cast<void*>(bir::darwin_MTLCreateSystemDefaultDevice);
    return nullptr;
}
