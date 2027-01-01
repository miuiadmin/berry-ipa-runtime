// 洁净室 Objective-C 2.0 运行时核心（libobjc.A.dylib）：类注册、SEL 驻留、IMP 查找、ARC 计数
#include "bir/objc.h"

#include <stdlib.h>
#include <string.h>
#include <unordered_map>

namespace bir {
namespace {

std::unordered_map<std::string, ObjcClass*> g_classes;
std::unordered_map<std::string, const char*> g_selectors;
ObjcClass* g_meta_root = nullptr;

const char* intern_sel(const char* name) {
    if (!name) return "";
    auto it = g_selectors.find(name);
    if (it != g_selectors.end()) return it->second;
    char* dup = strdup(name);
    g_selectors[name] = dup;
    return dup;
}

void* imp_alloc(void* cls_ptr, const char*) {
    return objc_alloc_object(static_cast<ObjcClass*>(cls_ptr));
}
void* imp_init(void* self, const char*) { return self; }
void* imp_new(void* cls_ptr, const char*) {
    return imp_init(objc_alloc_object(static_cast<ObjcClass*>(cls_ptr)), "init");
}

void* darwin_objc_getClass(const char* name) {
    if (!name) return nullptr;
    auto it = g_classes.find(name);
    return (it != g_classes.end()) ? it->second : nullptr;
}
const char* darwin_sel_registerName(const char* name) { return intern_sel(name); }
void* darwin_objc_allocateClassPair(void* super, const char* name, size_t extra) {
    return objc_register_builtin_class(name, static_cast<ObjcClass*>(super), extra);
}
void darwin_objc_registerClassPair(void*) {}
int darwin_class_addMethod(void* cls, const char* sel, void* imp, const char*) {
    if (!cls || !sel || !imp) return 0;
    objc_add_instance_method(static_cast<ObjcClass*>(cls), sel, imp);
    return 1;
}
void* darwin_objc_retain(void* obj) {
    if (obj) static_cast<ObjcObject*>(obj)->refcount++;
    return obj;
}
void darwin_objc_release(void* obj) {
    if (!obj) return;
    auto* h = static_cast<ObjcObject*>(obj);
    if (h->refcount < 1000000 && --h->refcount <= 0) {
        bir_objc_clear_deallocating(obj);
        if (h->kind == 1) delete static_cast<BirStringObj*>(obj);
        else if (h->kind == 2) delete static_cast<BirColorObj*>(obj);
        else if (h->kind == 3) delete static_cast<BirViewObj*>(obj);
        else free(obj);
    }
}
void* darwin_objc_autoreleasePoolPush() { return reinterpret_cast<void*>(0x1); }
void  darwin_objc_autoreleasePoolPop(void*) {}

} // namespace

void objc_init_runtime() {
    if (g_meta_root) return;
    g_meta_root = new ObjcClass();
    g_meta_root->name = "<MetaClass>";
    g_meta_root->hdr.isa = g_meta_root;
    g_meta_root->hdr.refcount = 1000000;

    ObjcClass* nsObj = objc_register_builtin_class("NSObject", nullptr);
    objc_add_class_method(nsObj, "alloc", reinterpret_cast<void*>(imp_alloc));
    objc_add_class_method(nsObj, "new", reinterpret_cast<void*>(imp_new));
    objc_add_instance_method(nsObj, "init", reinterpret_cast<void*>(imp_init));
}

void* objc_get_class(const char* name) { return darwin_objc_getClass(name); }

ObjcClass* objc_class_from_pointer(void* ptr) {
    if (!ptr) return nullptr;
    for (auto& kv : g_classes) {
        if (kv.second == ptr) return kv.second;
    }
    return nullptr;
}

ObjcClass* objc_register_builtin_class(const char* name, ObjcClass* super, size_t extra) {
    auto it = g_classes.find(name);
    if (it != g_classes.end()) return it->second;
    auto* c = new ObjcClass();
    c->hdr.isa = g_meta_root ? g_meta_root : c;
    c->hdr.refcount = 1000000;
    c->name = name;
    c->superclass = super;
    c->extra_bytes = extra;
    g_classes[name] = c;
    return c;
}

void objc_add_instance_method(ObjcClass* cls, const char* sel, void* imp) {
    for (auto& m : cls->instance_methods) if (m.sel == sel) { m.imp = imp; return; }
    cls->instance_methods.push_back({sel, imp});
}

void objc_add_class_method(ObjcClass* cls, const char* sel, void* imp) {
    for (auto& m : cls->class_methods) if (m.sel == sel) { m.imp = imp; return; }
    cls->class_methods.push_back({sel, imp});
}

void* objc_alloc_object(ObjcClass* cls) {
    if (!cls) return nullptr;
    if (cls->name == "NSString") { auto* s = new BirStringObj(); s->hdr.isa = cls; s->hdr.kind = 1; return s; }
    if (cls->name == "UIColor")  { auto* c = new BirColorObj();  c->hdr.isa = cls; c->hdr.kind = 2; return c; }
    if (cls->name == "UIView" || cls->name == "UIWindow" || cls->name == "UILabel" ||
        cls->name == "UIImageView" || cls->name == "UIControl" || cls->name == "UIButton" ||
        cls->name == "UIScrollView" || cls->name == "UITableView" ||
        cls->name == "UITableViewCell" ||
        cls->name == "UICollectionView" || cls->name == "UICollectionViewCell" ||
        cls->name == "UISegmentedControl" || cls->name == "UISlider" ||
        cls->name == "UIProgressView" ||
        cls->name == "UITextField" || cls->name == "UISwitch" ||
        cls->name == "UIActivityIndicatorView" || cls->name == "WKWebView" ||
        cls->name == "UIStackView" || cls->name == "MKMapView") {
        auto* v = new BirViewObj(); v->hdr.isa = cls; v->hdr.kind = 3; return v;
    }
    auto* o = static_cast<ObjcObject*>(calloc(1, sizeof(ObjcObject) + cls->extra_bytes));
    o->isa = cls; o->refcount = 1;
    return o;
}

} // namespace bir

#ifndef BIR_ARCH_ARM64
// 非 ARM64 主机编译单测时的占位声明（真实 ARM64 平台由 objc_msg_arm64.S 提供）
extern "C" void bir_objc_msgSend() {}
extern "C" void bir_objc_msgSendSuper2() {}
#endif

extern "C" void* bir_objc_lookup_super2_imp(void* super_struct, const char* sel) {
    if (!super_struct || !sel) return nullptr;
    struct ObjcSuper2 { void* receiver; bir::ObjcClass* current_class; };
    auto* s = static_cast<ObjcSuper2*>(super_struct);
    if (!s->current_class || !s->current_class->superclass) return nullptr;
    for (auto* c = s->current_class->superclass; c; c = c->superclass) {
        for (const auto& m : c->instance_methods) if (m.sel == sel) return m.imp;
    }
    return nullptr;
}

extern "C" void* bir_objc_lookup_imp(void* obj, const char* sel) {
    if (!obj || !sel) return nullptr;
    auto* hdr = static_cast<bir::ObjcObject*>(obj);
    if (hdr->isa == bir::g_meta_root) {
        for (auto* c = static_cast<bir::ObjcClass*>(obj); c; c = c->superclass) {
            for (const auto& m : c->class_methods) if (m.sel == sel) return m.imp;
        }
    }
    for (auto* c = hdr->isa; c; c = c->superclass) {
        for (const auto& m : c->instance_methods) if (m.sel == sel) return m.imp;
    }
    return nullptr;
}

extern "C" void* bir_resolve_objc_symbol(const char* s) {
    if (strcmp(s, "objc_msgSend") == 0) return reinterpret_cast<void*>(bir_objc_msgSend);
    if (strcmp(s, "objc_msgSendSuper2") == 0) return reinterpret_cast<void*>(bir_objc_msgSendSuper2);
    if (strcmp(s, "objc_getClass") == 0) return reinterpret_cast<void*>(bir::darwin_objc_getClass);
    if (strcmp(s, "sel_registerName") == 0) return reinterpret_cast<void*>(bir::darwin_sel_registerName);
    if (strcmp(s, "objc_allocateClassPair") == 0) return reinterpret_cast<void*>(bir::darwin_objc_allocateClassPair);
    if (strcmp(s, "objc_registerClassPair") == 0) return reinterpret_cast<void*>(bir::darwin_objc_registerClassPair);
    if (strcmp(s, "class_addMethod") == 0) return reinterpret_cast<void*>(bir::darwin_class_addMethod);
    if (strcmp(s, "objc_retain") == 0) return reinterpret_cast<void*>(bir::darwin_objc_retain);
    if (strcmp(s, "objc_release") == 0) return reinterpret_cast<void*>(bir::darwin_objc_release);
    if (strcmp(s, "objc_autoreleasePoolPush") == 0) return reinterpret_cast<void*>(bir::darwin_objc_autoreleasePoolPush);
    if (strcmp(s, "objc_autoreleasePoolPop") == 0) return reinterpret_cast<void*>(bir::darwin_objc_autoreleasePoolPop);
    return nullptr;
}
