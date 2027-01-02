// Real Apple Objective-C 2.0 Mach-O 元数据节装载器：
// 解析 Xcode 编译出的 __objc_selrefs / __objc_classlist / __objc_catlist / __cfstring，
// 同时支持经典指针 method_t 与 iOS 14+ 小型相对偏移 method_t (flag 0x80000000)！
#include "bir/diag.h"
#include "bir/macho.h"
#include "bir/objc.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <functional>

namespace bir {
namespace {

// Apple Objective-C 2.0 64-bit ABI 结构（clang/Xcode 标准产出）
struct AppleClassRo64 {
    uint32_t flags;
    uint32_t instanceStart;
    uint32_t instanceSize;
    uint32_t reserved;
    uint64_t ivarLayout;
    const char* name;
    const void* baseMethods;
    const void* baseProtocols;
    const void* ivars;
    uint64_t weakIvarLayout;
    const void* baseProperties;
};

struct AppleClass64 {
    AppleClass64* isa;
    AppleClass64* superclass;
    void* cache_buckets;
    uint64_t cache_mask;
    uint64_t data_bits; // 低 3 位为标志位，掩码 ~7ull 指向 AppleClassRo64
};

struct AppleMethodListHeader {
    uint32_t entsizeAndFlags; // bit31 (0x80000000) = small relative method_t
    uint32_t count;
};

struct AppleMethodBig {
    const char* name;
    const char* types;
    void* imp;
};

struct AppleMethodSmall {
    int32_t name_off;  // 相对自身地址 -> const char* const* (或直接 SEL 字符串)
    int32_t types_off;
    int32_t imp_off;
};

struct AppleCategory64 {
    const char* name;
    AppleClass64* cls;
    const void* instanceMethods;
    const void* classMethods;
    const void* protocols;
    const void* instanceProperties;
};

// Apple @"..." 编译期常量字符串布局 (__cfstring)
struct AppleCFConstantString64 {
    void* isa;
    uint64_t flags;
    const char* data;
    uint64_t length;
};

constexpr uint32_t kSmallMethodListFlag = 0x80000000u;

void load_method_list(ObjcClass* target, const void* raw_list, bool is_class_method) {
    if (!target || !raw_list) return;
    auto* hdr = static_cast<const AppleMethodListHeader*>(raw_list);
    bool is_small = (hdr->entsizeAndFlags & kSmallMethodListFlag) != 0;
    uint32_t entsize = hdr->entsizeAndFlags & 0xFFFFu;
    const auto* cursor = reinterpret_cast<const uint8_t*>(raw_list) + sizeof(AppleMethodListHeader);

    for (uint32_t i = 0; i < hdr->count; i++) {
        const char* sel_name = nullptr;
        void* imp = nullptr;

        if (is_small) {
            auto* sm = reinterpret_cast<const AppleMethodSmall*>(cursor);
            // small method: name_off 指向 __objc_selrefs 槽（二级指针）或直接字符串；先解引用指针判断
            const auto* name_slot = reinterpret_cast<const uint8_t*>(&sm->name_off) + sm->name_off;
            sel_name = *reinterpret_cast<const char* const*>(name_slot);
            imp = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(&sm->imp_off) + sm->imp_off);
            cursor += (entsize >= sizeof(AppleMethodSmall)) ? entsize : sizeof(AppleMethodSmall);
        } else {
            auto* bm = reinterpret_cast<const AppleMethodBig*>(cursor);
            sel_name = bm->name;
            imp = bm->imp;
            cursor += (entsize >= sizeof(AppleMethodBig)) ? entsize : sizeof(AppleMethodBig);
        }

        if (sel_name && imp) {
            if (target->name == "ASDisplayNode" || target->name.find("StatusBar") != std::string::npos) {
                if (strcmp(sel_name, "view") == 0 || strcmp(sel_name, "setViewBlock:") == 0 || strcmp(sel_name, "init") == 0) {
                    bir_diag_log(BIR_DIAG_INFO, "objc", "methodload %s sel=%s imp=%p class_method=%d",
                                 target->name.c_str(), sel_name, imp, is_class_method ? 1 : 0);
                }
            }
            auto regSel = reinterpret_cast<const char* (*)(const char*)>(bir_resolve_objc_symbol("sel_registerName"));
            const char* interned = regSel ? regSel(sel_name) : sel_name;
            if (is_class_method) objc_add_class_method(target, interned, imp);
            else objc_add_instance_method(target, interned, imp);
        }
    }
}

struct PendingSuperclass {
    ObjcClass* cls;
    std::string super_name;
};
std::vector<PendingSuperclass> g_pending_superclasses;

void patch_pending_superclasses(const std::function<void*(const char*)>& getCls) {
    if (!getCls) return;
    for (size_t i = 0; i < g_pending_superclasses.size();) {
        auto& p = g_pending_superclasses[i];
        void* hit = getCls(p.super_name.c_str());
        if (hit) {
            p.cls->superclass = static_cast<ObjcClass*>(hit);
            g_pending_superclasses.erase(g_pending_superclasses.begin() + static_cast<long>(i));
        } else {
            ++i;
        }
    }
}

ObjcClass* resolve_or_create_apple_class(const AppleClass64* ac) {
    if (!ac) return nullptr;
    if (!bir_diag_is_module_address(ac)) {
        bir_diag_log(BIR_DIAG_WARN, "objc", "class ptr outside mapped module: ac=0x%llx",
                     (unsigned long long)(uintptr_t)ac);
        return nullptr;
    }
    auto* ro = reinterpret_cast<const AppleClassRo64*>(ac->data_bits & ~7ull);
    if (!ro || !bir_diag_is_module_address(ro)) {
        bir_diag_log(BIR_DIAG_WARN, "objc", "invalid class data ptr ac=0x%llx data_bits=0x%llx ro=0x%llx",
                     (unsigned long long)(uintptr_t)ac, (unsigned long long)ac->data_bits,
                     (unsigned long long)(uintptr_t)ro);
        return nullptr;
    }
    if (!ro->name) return nullptr;

    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    ObjcClass* super_cls = nullptr;
    std::string pending_super_name;
    if (ac->superclass) {
        // 1) 已注册的包装类（符号绑定/先前 classlist 条目或其它框架）
        if (ObjcClass* reg = objc_class_from_pointer(const_cast<AppleClass64*>(ac->superclass))) {
            super_cls = reg;
        } else if (bir_diag_is_module_address(ac->superclass)) {
            // 2) 同映像/其它映像的原始 AppleClass64：读取 ro->name，按名称查找包装类
            const AppleClass64* raw_super = ac->superclass;
            auto* sro = reinterpret_cast<const AppleClassRo64*>(raw_super->data_bits & ~7ull);
            if (sro && sro->name && sro->name[0]) {
                pending_super_name = sro->name;
                if (getCls) super_cls = static_cast<ObjcClass*>(getCls(sro->name));
            }
        } else {
            // 3) 外部绑定进来的 VTable/包装对象（ObjcClass*）
            auto* candidate = reinterpret_cast<const ObjcObject*>(ac->superclass);
            if (candidate->isa && candidate->refcount > 0 && candidate->refcount <= 1000000) {
                // 已绑定包装类：来自 objc_getClass 返回的 ObjcClass 堆对象
                super_cls = objc_class_from_pointer(const_cast<ObjcObject*>(candidate));
            }
        }
    }
    if (!super_cls && getCls) super_cls = static_cast<ObjcClass*>(getCls("NSObject"));

    ObjcClass* cls = objc_register_builtin_class(ro->name, super_cls, ro->instanceSize);
    if (strstr(ro->name, "StatusBar") || strstr(ro->name, "ASDisplayNode")) {
        if (ro->ivars) {
            const uint8_t* ivp = reinterpret_cast<const uint8_t*>(ro->ivars);
            uint32_t entsz = 0, cnt = 0;
            memcpy(&entsz, ivp, 4); memcpy(&cnt, ivp + 4, 4);
            bir_diag_log(BIR_DIAG_INFO, "objc", "ivarlist %s ptr=%p entsz=%08x cnt=%u", ro->name, ro->ivars, entsz, cnt);
            const uint32_t stride = (entsz & 0xffffu) ? (entsz & 0xffffu) : 32u;
            for (uint32_t ii = 0; ii < cnt && ii < 12; ++ii) {
                const uint8_t* ent = ivp + 8 + static_cast<size_t>(ii) * stride;
                const uint8_t* offptr = nullptr;
                memcpy(&offptr, ent, sizeof(offptr));
                uint64_t offval = 0;
                if (offptr && bir_diag_is_module_address(offptr)) memcpy(&offval, offptr, 8);
                bir_diag_log(BIR_DIAG_INFO, "objc", "  ivar[%u] offptr=%p offval=%llu", ii, offptr, (unsigned long long)offval);
            }
        }

        bir_diag_log(BIR_DIAG_INFO, "objc",
                     "classmeta %s ac=%p ro=%p flags=%08x istart=%u isize=%u raw_super=%p pending=%s super=%s super_extra=%zu",
                     ro->name, ac, ro, ro->flags, ro->instanceStart, ro->instanceSize,
                     ac->superclass, pending_super_name.c_str(),
                     super_cls ? super_cls->name.c_str() : "(nil)",
                     super_cls ? super_cls->extra_bytes : 0u);
    }
    if (!pending_super_name.empty() &&
        cls->superclass != static_cast<ObjcClass*>(getCls ? getCls(pending_super_name.c_str()) : nullptr)) {
        g_pending_superclasses.push_back({cls, pending_super_name});
    }
    cls->guest_layout = true;
    // 将 guest 静态 ObjC 类对象及其 metaclass 映射到运行时类包装
    const void* raw_meta = (ac->isa && bir_diag_is_module_address(ac->isa)) ? ac->isa : nullptr;
    objc_register_raw_class_objects(ac, raw_meta, cls);
    load_method_list(cls, ro->baseMethods, false);

    // 注册元类上的 +classMethod
    if (ac->isa) {
        auto* mro = reinterpret_cast<const AppleClassRo64*>(ac->isa->data_bits & ~7ull);
        if (mro && mro->baseMethods) load_method_list(cls, mro->baseMethods, true);
    }
    return cls;
}

bool sect_is(const Section64* s, const char* want) {
    return strncmp(s->sectname, want, 16) == 0;
}

} // namespace

void register_macho_objc_sections(const std::vector<const Section64*>& all_sections, int64_t slide) {
    auto regSel = reinterpret_cast<const char* (*)(const char*)>(bir_resolve_objc_symbol("sel_registerName"));
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));

    // 1. 优先驻留 __objc_selrefs，保证后续 small relative method_t 解引用拿到规范 SEL
    for (const auto* s : all_sections) {
        if (!sect_is(s, "__objc_selrefs") || s->size < 8) continue;
        auto* slots = reinterpret_cast<const char**>(static_cast<int64_t>(s->addr) + slide);
        size_t n = (size_t)(s->size / 8u);
        bir_diag_log(BIR_DIAG_INFO, "objc", "selrefs begin count=%zu", n);
        for (size_t i = 0; i < n; i++) {
            if (slots[i] && regSel) slots[i] = regSel(slots[i]);
        }
        bir_diag_log(BIR_DIAG_INFO, "objc", "selrefs done count=%zu", n);
    }

    // 2. 注册 __objc_classlist 中的全部 Objective-C 类与方法
    for (const auto* s : all_sections) {
        if (!sect_is(s, "__objc_classlist") || s->size < 8) continue;
        auto* list = reinterpret_cast<AppleClass64* const*>(static_cast<int64_t>(s->addr) + slide);
        size_t n = (size_t)(s->size / 8u);
        bir_diag_log(BIR_DIAG_INFO, "objc", "classlist begin count=%zu", n);
        for (size_t i = 0; i < n; i++) {
            resolve_or_create_apple_class(list[i]);
        }
        bir_diag_log(BIR_DIAG_INFO, "objc", "classlist done count=%zu", n);
    }
    patch_pending_superclasses([&](const char* nm) -> void* { return getCls ? getCls(nm) : nullptr; });

    // 3. 应用 __objc_catlist Objective-C Category 扩展方法
    for (const auto* s : all_sections) {
        if (!sect_is(s, "__objc_catlist") || s->size < 8) continue;
        auto* list = reinterpret_cast<AppleCategory64* const*>(static_cast<int64_t>(s->addr) + slide);
        size_t n = (size_t)(s->size / 8u);
        bir_diag_log(BIR_DIAG_INFO, "objc", "catlist begin count=%zu", n);
        for (size_t i = 0; i < n; i++) {
            const AppleCategory64* cat = list[i];
            if (!cat || !bir_diag_is_module_address(cat)) continue;
            if (!cat->cls) continue;
            ObjcClass* target = nullptr;
            if (bir_diag_is_module_address(cat->cls)) {
                target = resolve_or_create_apple_class(cat->cls);
            } else {
                // 目标类位于其他框架或内置运行时，cls 是已绑定/解析出的 ObjcClass*（堆对象）
                target = objc_class_from_pointer(cat->cls);
                if (!target) {
                    bir_diag_log(BIR_DIAG_WARN, "objc", "category unresolved class ptr=0x%llx",
                                 (unsigned long long)(uintptr_t)cat->cls);
                }
            }
            if (!target) continue;
            load_method_list(target, cat->instanceMethods, false);
            load_method_list(target, cat->classMethods, true);
        }
        bir_diag_log(BIR_DIAG_INFO, "objc", "catlist done count=%zu", n);
    }

    // 4. 修补 __cfstring (@"...") 常量字符串，使其 isa 指向活的 NSConstantString/NSString 类
    void* const_str_cls = getCls ? getCls("NSConstantString") : nullptr;
    if (!const_str_cls && getCls) const_str_cls = getCls("NSString");
    for (const auto* s : all_sections) {
        if (!sect_is(s, "__cfstring") || s->size < sizeof(AppleCFConstantString64)) continue;
        auto* strs = reinterpret_cast<AppleCFConstantString64*>(static_cast<int64_t>(s->addr) + slide);
        size_t n = (size_t)(s->size / sizeof(AppleCFConstantString64));
        bir_diag_log(BIR_DIAG_INFO, "objc", "cfstring begin count=%zu", n);
        for (size_t i = 0; i < n; i++) {
            strs[i].isa = const_str_cls;
        }
        bir_diag_log(BIR_DIAG_INFO, "objc", "cfstring done count=%zu", n);
    }
}

} // namespace bir
