// 洁净室 Objective-C 2.0 扩展运行时（libobjc.A.dylib）：
// 1. 线程安全 Associated Objects（ASSIGN / RETAIN / COPY 及 nil 删除）
// 2. 动态反射与真实 Method Swizzling（稳定 Method 句柄、超类链查找、实时 IMP 交换与替换）
// 3. ARC Weak 引用表与快速 ARC 辅助函数（objc_storeStrong、TLS 返回值交接、全套 Weak API）
#include "bir/diag.h"
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 公共辅助：对象指针校验与基础 libobjc 符号转发
// ============================================================================

constexpr uintptr_t kTaggedPointerTopBit = static_cast<uintptr_t>(1) << 63;

inline bool is_heap_objc_object(const void* obj) {
    if (!obj) return false;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    // Android bionic/scudo 堆指针带顶字节 0xB4 标签（bit63=1），属于真实堆对象；
    // 仅以低位标记判定 tagged pointer。
    (void)kTaggedPointerTopBit;
    if ((bits & 0x7u) != 0u) {
        return false;
    }
    return bits >= 0x10000u;
}

inline void* rt_retain(void* obj) {
    if (!is_heap_objc_object(obj)) return obj;
    using RetainFn = void* (*)(void*);
    auto fn = reinterpret_cast<RetainFn>(bir_resolve_objc_symbol("objc_retain"));
    return fn ? fn(obj) : obj;
}

inline void rt_release(void* obj) {
    if (!is_heap_objc_object(obj)) return;
    using ReleaseFn = void (*)(void*);
    auto fn = reinterpret_cast<ReleaseFn>(bir_resolve_objc_symbol("objc_release"));
    if (fn) fn(obj);
}

inline ObjcClass* rt_get_class(const char* name) {
    if (!name) return nullptr;
    using GetClassFn = void* (*)(const char*);
    auto fn = reinterpret_cast<GetClassFn>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

inline const char* rt_intern_sel(const char* name) {
    if (!name) return nullptr;
    using RegSelFn = const char* (*)(const char*);
    auto fn = reinterpret_cast<RegSelFn>(bir_resolve_objc_symbol("sel_registerName"));
    return fn ? fn(name) : name;
}

inline bool is_root_metaclass_obj(const ObjcClass* cls) {
    return cls && cls->hdr.isa == cls && cls->name == "<MetaClass>";
}

// ============================================================================
// 第一部分：线程安全 Associated Objects
// ============================================================================

// Apple <objc/runtime.h> objc_AssociationPolicy 位语义：
//   OBJC_ASSOCIATION_ASSIGN           = 0      (0x000)
//   OBJC_ASSOCIATION_RETAIN_NONATOMIC = 1      (0x001)
//   OBJC_ASSOCIATION_COPY_NONATOMIC   = 3      (0x003)
//   OBJC_ASSOCIATION_RETAIN           = 01401  (0x301)
//   OBJC_ASSOCIATION_COPY             = 01403  (0x303)
inline bool assoc_policy_is_copy(uintptr_t policy) {
    return (policy & 0x3u) == 0x3u;
}

inline bool assoc_policy_is_retain(uintptr_t policy) {
    return (policy & 0x3u) == 0x1u;
}

inline bool assoc_policy_is_owned(uintptr_t policy) {
    return (policy & 0x1u) != 0u;
}

struct AssocEntry {
    void*     value  = nullptr;
    uintptr_t policy = 0u;
};

std::mutex g_assoc_mutex;
std::unordered_map<const void*, std::unordered_map<const void*, AssocEntry>> g_assoc_table;

void* acquire_associated_value(void* value, uintptr_t policy) {
    if (!value) return nullptr;
    if (assoc_policy_is_copy(policy)) {
        if (is_heap_objc_object(value)) {
            if (void* imp = bir_objc_lookup_imp(value, "copy")) {
                void* copied =
                    reinterpret_cast<void* (*)(void*, const char*)>(imp)(value, "copy");
                if (copied) return copied;
            }
            if (void* imp = bir_objc_lookup_imp(value, "copyWithZone:")) {
                void* copied = reinterpret_cast<void* (*)(void*, const char*, void*)>(imp)(
                    value, "copyWithZone:", nullptr);
                if (copied) return copied;
            }
            auto* hdr = static_cast<ObjcObject*>(value);
            if (hdr->kind == 1) {
                // BirStringObj 独立拷贝，确保 COPY 策略语义与 Foundation NSString 一致
                auto* src = static_cast<BirStringObj*>(value);
                auto* dst = new BirStringObj();
                dst->hdr.isa      = src->hdr.isa;
                dst->hdr.refcount = 1;
                dst->hdr.kind     = 1;
                dst->text         = src->text;
                return dst;
            }
            return rt_retain(value);
        }
        return value;
    }
    if (assoc_policy_is_retain(policy)) {
        return rt_retain(value);
    }
    return value;
}

void rt_objc_setAssociatedObject(void* obj, const void* key, void* value, uintptr_t policy) {
    if (!obj) return;

    // 严禁在持有 g_assoc_mutex 时调用 copy / retain / release，避免重入死锁
    void* new_val = acquire_associated_value(value, policy);
    AssocEntry old_entry{};

    {
        std::lock_guard<std::mutex> lk(g_assoc_mutex);
        if (new_val) {
            auto& bucket = g_assoc_table[obj];
            auto it = bucket.find(key);
            if (it != bucket.end()) {
                old_entry = it->second;
                it->second = AssocEntry{new_val, policy};
            } else {
                bucket.emplace(key, AssocEntry{new_val, policy});
            }
        } else {
            auto obj_it = g_assoc_table.find(obj);
            if (obj_it != g_assoc_table.end()) {
                auto key_it = obj_it->second.find(key);
                if (key_it != obj_it->second.end()) {
                    old_entry = key_it->second;
                    obj_it->second.erase(key_it);
                    if (obj_it->second.empty()) {
                        g_assoc_table.erase(obj_it);
                    }
                }
            }
        }
    }

    if (old_entry.value && assoc_policy_is_owned(old_entry.policy)) {
        rt_release(old_entry.value);
    }
}

void* rt_objc_getAssociatedObject(void* obj, const void* key) {
    if (!obj) return nullptr;
    std::lock_guard<std::mutex> lk(g_assoc_mutex);
    auto obj_it = g_assoc_table.find(obj);
    if (obj_it == g_assoc_table.end()) return nullptr;
    auto key_it = obj_it->second.find(key);
    if (key_it == obj_it->second.end()) return nullptr;
    return key_it->second.value;
}

void rt_objc_removeAssociatedObjects(void* obj) {
    if (!obj) return;
    std::unordered_map<const void*, AssocEntry> removed;
    {
        std::lock_guard<std::mutex> lk(g_assoc_mutex);
        auto it = g_assoc_table.find(obj);
        if (it == g_assoc_table.end()) return;
        removed = std::move(it->second);
        g_assoc_table.erase(it);
    }
    for (const auto& kv : removed) {
        if (kv.second.value && assoc_policy_is_owned(kv.second.policy)) {
            rt_release(kv.second.value);
        }
    }
}

// ============================================================================
// 第二部分：动态反射与真实 Method Swizzling
// ============================================================================

// 稳定 Method 句柄：继承 ObjcMethod，保证 static_cast<ObjcMethod*>(handle) 直接可读 .sel/.imp，
// 且即使 ObjcClass::instance_methods / class_methods 因 push_back 发生扩容重分配也绝不悬空。
struct MethodHandle : ObjcMethod {
    ObjcClass*  owner_class     = nullptr;
    bool        is_class_method = false;
    std::string type_encoding;
};

// 每类专属 MetaClass 代理：继承 ObjcClass，保证 class_getName / class_getInstanceMethod(meta, ...)
// 与 class_replaceMethod(meta, ...) 无缝路由到目标类的 class_methods。
struct MetaClassProxy : ObjcClass {
    ObjcClass* target_class = nullptr;
};

struct MethodKey {
    ObjcClass*  owner_class     = nullptr;
    bool        is_class_method = false;
    std::string sel;

    bool operator==(const MethodKey& o) const {
        return owner_class == o.owner_class &&
               is_class_method == o.is_class_method &&
               sel == o.sel;
    }
};

struct MethodKeyHash {
    size_t operator()(const MethodKey& k) const {
        const size_t h1 = std::hash<const void*>{}(k.owner_class);
        const size_t h2 = std::hash<std::string>{}(k.sel);
        const size_t h3 = k.is_class_method ? 0x9e3779b97f4a7c15ull : 0ull;
        return h1 ^ (h2 * 11400714819323198485ull) ^ h3;
    }
};

std::mutex g_method_mutex;
std::unordered_map<MethodKey, std::unique_ptr<MethodHandle>, MethodKeyHash> g_method_handles;
std::unordered_set<const void*>                                             g_method_handle_set;
std::unordered_map<ObjcClass*, std::unique_ptr<MetaClassProxy>>             g_class_to_meta;
std::unordered_map<const void*, ObjcClass*>                                 g_meta_to_class;

MetaClassProxy* get_or_create_metaclass_locked(ObjcClass* cls) {
    if (!cls) return nullptr;
    auto it = g_class_to_meta.find(cls);
    if (it != g_class_to_meta.end()) {
        return it->second.get();
    }
    auto proxy          = std::make_unique<MetaClassProxy>();
    proxy->hdr.isa      = cls->hdr.isa;
    proxy->hdr.refcount = 1000000;
    proxy->hdr.kind     = 0;
    proxy->name         = cls->name;
    proxy->superclass   = nullptr;
    proxy->extra_bytes  = 0;
    proxy->target_class = cls;

    MetaClassProxy* raw = proxy.get();
    g_meta_to_class[raw] = cls;
    g_class_to_meta.emplace(cls, std::move(proxy));
    return raw;
}

ObjcClass* unwrap_metaclass_locked(const void* maybe_meta) {
    auto it = g_meta_to_class.find(maybe_meta);
    return (it != g_meta_to_class.end()) ? it->second : nullptr;
}

ObjcMethod* find_vec_method_locked(ObjcClass* cls, bool is_class_method, const std::string& sel) {
    if (!cls) return nullptr;
    auto& vec = is_class_method ? cls->class_methods : cls->instance_methods;
    for (auto& m : vec) {
        if (m.sel == sel) return &m;
    }
    return nullptr;
}

MethodHandle* get_or_create_method_handle_locked(ObjcClass* cls,
                                                 bool is_class_method,
                                                 const std::string& sel,
                                                 void* imp) {
    MethodKey key{cls, is_class_method, sel};
    auto it = g_method_handles.find(key);
    if (it != g_method_handles.end()) {
        it->second->imp = imp;
        return it->second.get();
    }
    auto h             = std::make_unique<MethodHandle>();
    h->sel             = sel;
    h->imp             = imp;
    h->owner_class     = cls;
    h->is_class_method = is_class_method;
    h->type_encoding   = "v@:";
    MethodHandle* raw  = h.get();
    g_method_handle_set.insert(static_cast<const ObjcMethod*>(raw));
    g_method_handles.emplace(std::move(key), std::move(h));
    return raw;
}

void* rt_class_getInstanceMethod(void* cls, const char* sel) {
    if (!cls || !sel) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);

    if (ObjcClass* target = unwrap_metaclass_locked(cls)) {
        for (ObjcClass* c = target; c; c = c->superclass) {
            for (auto& m : c->class_methods) {
                if (m.sel == sel) {
                    return static_cast<ObjcMethod*>(
                        get_or_create_method_handle_locked(c, true, m.sel, m.imp));
                }
            }
        }
        return nullptr;
    }

    for (ObjcClass* c = static_cast<ObjcClass*>(cls); c; c = c->superclass) {
        for (auto& m : c->instance_methods) {
            if (m.sel == sel) {
                return static_cast<ObjcMethod*>(
                    get_or_create_method_handle_locked(c, false, m.sel, m.imp));
            }
        }
    }
    return nullptr;
}

void* rt_class_getClassMethod(void* cls, const char* sel) {
    if (!cls || !sel) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);

    ObjcClass* target = unwrap_metaclass_locked(cls);
    ObjcClass* start  = target ? target : static_cast<ObjcClass*>(cls);
    for (ObjcClass* c = start; c; c = c->superclass) {
        for (auto& m : c->class_methods) {
            if (m.sel == sel) {
                return static_cast<ObjcMethod*>(
                    get_or_create_method_handle_locked(c, true, m.sel, m.imp));
            }
        }
    }
    return nullptr;
}

void* rt_method_getImplementation(void* method) {
    if (!method) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    if (g_method_handle_set.count(method) != 0u) {
        auto* h = static_cast<MethodHandle*>(static_cast<ObjcMethod*>(method));
        if (ObjcMethod* live = find_vec_method_locked(h->owner_class, h->is_class_method, h->sel)) {
            h->imp = live->imp;
        }
        return h->imp;
    }
    return static_cast<ObjcMethod*>(method)->imp;
}

void* rt_method_setImplementation(void* method, void* new_imp) {
    if (!method) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    if (g_method_handle_set.count(method) != 0u) {
        auto* h = static_cast<MethodHandle*>(static_cast<ObjcMethod*>(method));
        void* old_imp = h->imp;
        if (ObjcMethod* live = find_vec_method_locked(h->owner_class, h->is_class_method, h->sel)) {
            old_imp   = live->imp;
            live->imp = new_imp;
        } else if (h->owner_class) {
            auto& vec =
                h->is_class_method ? h->owner_class->class_methods : h->owner_class->instance_methods;
            vec.push_back(ObjcMethod{h->sel, new_imp});
        }
        h->imp = new_imp;
        return old_imp;
    }
    auto* raw     = static_cast<ObjcMethod*>(method);
    void* old_imp = raw->imp;
    raw->imp      = new_imp;
    return old_imp;
}

void rt_method_exchangeImplementations(void* m1, void* m2) {
    if (!m1 || !m2 || m1 == m2) return;
    std::lock_guard<std::mutex> lk(g_method_mutex);

    auto resolve_entry = [](void* raw, MethodHandle*& out_handle, ObjcMethod*& out_live) {
        if (g_method_handle_set.count(raw) != 0u) {
            out_handle = static_cast<MethodHandle*>(static_cast<ObjcMethod*>(raw));
            out_live   = find_vec_method_locked(
                out_handle->owner_class, out_handle->is_class_method, out_handle->sel);
            if (!out_live) out_live = out_handle;
        } else {
            out_handle = nullptr;
            out_live   = static_cast<ObjcMethod*>(raw);
        }
    };

    MethodHandle* h1 = nullptr;
    MethodHandle* h2 = nullptr;
    ObjcMethod*   l1 = nullptr;
    ObjcMethod*   l2 = nullptr;
    resolve_entry(m1, h1, l1);
    resolve_entry(m2, h2, l2);
    if (!l1 || !l2) return;

    void* imp1 = l1->imp;
    void* imp2 = l2->imp;
    l1->imp    = imp2;
    l2->imp    = imp1;
    if (h1) h1->imp = imp2;
    if (h2) h2->imp = imp1;
}

void* rt_class_replaceMethod(void* cls, const char* sel, void* imp, const char* types) {
    if (!cls || !sel) return nullptr;
    const char* interned = rt_intern_sel(sel);
    const std::string sel_str = interned ? interned : sel;

    std::lock_guard<std::mutex> lk(g_method_mutex);
    ObjcClass* target          = unwrap_metaclass_locked(cls);
    const bool is_class_method = (target != nullptr);
    if (!target) target = static_cast<ObjcClass*>(cls);

    void* old_imp = nullptr;
    if (ObjcMethod* existing = find_vec_method_locked(target, is_class_method, sel_str)) {
        old_imp       = existing->imp;
        existing->imp = imp;
    } else {
        auto& vec = is_class_method ? target->class_methods : target->instance_methods;
        vec.push_back(ObjcMethod{sel_str, imp});
    }

    // 若已有对应稳定 Method 句柄，立即同步其镜像字段与类型编码
    auto it = g_method_handles.find(MethodKey{target, is_class_method, sel_str});
    if (it != g_method_handles.end()) {
        it->second->imp = imp;
        if (types) it->second->type_encoding = types;
    }
    return old_imp;
}

const char* rt_method_getName(void* method) {
    if (!method) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    const auto* m = static_cast<const ObjcMethod*>(method);
    return rt_intern_sel(m->sel.c_str());
}

const char* rt_method_getTypeEncoding(void* method) {
    if (!method) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    if (g_method_handle_set.count(method) != 0u) {
        auto* h = static_cast<MethodHandle*>(static_cast<ObjcMethod*>(method));
        return h->type_encoding.c_str();
    }
    return "v@:";
}

void* rt_class_getSuperclass(void* cls) {
    if (!cls) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    if (ObjcClass* target = unwrap_metaclass_locked(cls)) {
        if (target->superclass) {
            return static_cast<ObjcClass*>(get_or_create_metaclass_locked(target->superclass));
        }
        // Apple ObjC 2.0 ABI：根元类的 superclass 是根类（NSObject）
        return target;
    }
    return static_cast<ObjcClass*>(cls)->superclass;
}

const char* rt_class_getName(void* cls) {
    if (!cls) return "nil";
    return static_cast<const ObjcClass*>(cls)->name.c_str();
}

int rt_class_isMetaClass(void* cls) {
    if (!cls) return 0;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    if (unwrap_metaclass_locked(cls) != nullptr) return 1;
    return is_root_metaclass_obj(static_cast<const ObjcClass*>(cls)) ? 1 : 0;
}

void* rt_object_getClass(void* obj) {
    if (!is_heap_objc_object(obj)) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_method_mutex);
        if (unwrap_metaclass_locked(obj) != nullptr) {
            return static_cast<ObjcObject*>(obj)->isa;
        }
        auto* hdr = static_cast<ObjcObject*>(obj);
        if (is_root_metaclass_obj(hdr->isa)) {
            if (is_root_metaclass_obj(static_cast<const ObjcClass*>(obj))) {
                return hdr->isa;
            }
            return static_cast<ObjcClass*>(
                get_or_create_metaclass_locked(static_cast<ObjcClass*>(obj)));
        }
        if (ObjcClass* resolved = objc_class_from_pointer(hdr->isa)) return resolved;
        return hdr->isa;
    }
}

void* rt_object_setClass(void* obj, void* cls) {
    if (!is_heap_objc_object(obj)) return nullptr;
    auto* hdr = static_cast<ObjcObject*>(obj);
    void* old = hdr->isa;
    hdr->isa  = static_cast<ObjcClass*>(cls);
    return old;
}

const char* rt_object_getClassName(void* obj) {
    if (!obj) return "nil";
    return rt_class_getName(rt_object_getClass(obj));
}

const char* rt_sel_getName(const char* sel) {
    if (!sel) return "<null selector>";
    return sel;
}

int rt_sel_isEqual(const char* lhs, const char* rhs) {
    if (lhs == rhs) return 1;
    if (!lhs || !rhs) return 0;
    return strcmp(lhs, rhs) == 0 ? 1 : 0;
}

void* rt_objc_lookUpClass(const char* name) {
    return rt_get_class(name);
}

void* rt_objc_getMetaClass(const char* name) {
    ObjcClass* cls = rt_get_class(name);
    if (!cls) return nullptr;
    std::lock_guard<std::mutex> lk(g_method_mutex);
    return static_cast<ObjcClass*>(get_or_create_metaclass_locked(cls));
}

void* rt_class_getMethodImplementation(void* cls, const char* sel) {
    void* m = rt_class_getInstanceMethod(cls, sel);
    return m ? rt_method_getImplementation(m) : nullptr;
}

int rt_class_respondsToSelector(void* cls, const char* sel) {
    return rt_class_getInstanceMethod(cls, sel) != nullptr ? 1 : 0;
}

size_t rt_class_getInstanceSize(void* cls) {
    if (!cls) return 0u;
    const auto* c = static_cast<const ObjcClass*>(cls);
    if (c->guest_layout) return objc_class_total_size(c);
    return sizeof(ObjcObject) + c->extra_bytes;
}

// ============================================================================
// 第三部分：ARC Weak 引用表与快速 ARC 辅助函数
// ============================================================================

std::mutex g_weak_mutex;
std::unordered_map<void**, void*>                      g_weak_loc_to_obj;
std::unordered_map<void*, std::unordered_set<void**>>  g_weak_obj_to_locs;

// 使用平凡原始指针 thread_local，避免 Android Bionic 下非平凡 TLS 析构依赖
thread_local void* g_tls_autoreleased_rv = nullptr;

void weak_unregister_location_locked(void** location) {
    auto loc_it = g_weak_loc_to_obj.find(location);
    if (loc_it == g_weak_loc_to_obj.end()) return;
    void* old_obj = loc_it->second;
    g_weak_loc_to_obj.erase(loc_it);

    auto obj_it = g_weak_obj_to_locs.find(old_obj);
    if (obj_it != g_weak_obj_to_locs.end()) {
        obj_it->second.erase(location);
        if (obj_it->second.empty()) {
            g_weak_obj_to_locs.erase(obj_it);
        }
    }
}

void weak_clear_referent(void* obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> lk(g_weak_mutex);
    auto obj_it = g_weak_obj_to_locs.find(obj);
    if (obj_it == g_weak_obj_to_locs.end()) return;
    for (void** loc : obj_it->second) {
        if (loc) *loc = nullptr;
        g_weak_loc_to_obj.erase(loc);
    }
    g_weak_obj_to_locs.erase(obj_it);
}

void clear_deallocating_object(void* obj) {
    if (!obj) return;
    weak_clear_referent(obj);
    rt_objc_removeAssociatedObjects(obj);
}

void* rt_objc_destructInstance(void* obj) {
    clear_deallocating_object(obj);
    return obj;
}

void rt_objc_storeStrong(void** location, void* obj) {
    if (!location) return;
    void* prev = *location;
    if (obj == prev) return;

    rt_retain(obj);
    *location = obj;

    if (prev) {
        // 若 prev 引用计数将在本次 release 归零，提前清零所有指向 prev 的弱引用与关联对象
        if (is_heap_objc_object(prev)) {
            const auto* hdr = static_cast<const ObjcObject*>(prev);
            if (hdr->refcount < 1000000 && hdr->refcount <= 1) {
                clear_deallocating_object(prev);
            }
        }
        rt_release(prev);
    }
}

extern "C" void* bir_objc_lookup_imp(void* obj, const char* sel);

void* rt_objc_getProperty(void* self, const char* _cmd, long offset, int atomic) {
    (void)_cmd;
    (void)atomic;
    if (!self) return nullptr;
    void* value = nullptr;
    memcpy(&value, static_cast<const char*>(self) + offset, sizeof(value));
    return value;
}

static void rt_objc_store_property_value(void* self, long offset, void* value, bool copy_value) {
    if (!self) return;
    void* stored = value;
    if (copy_value && value) {
        const char* sel = "copy";
        void* imp = bir_objc_lookup_imp(value, sel);
        if (!imp) {
            sel = "copyWithZone:";
            imp = bir_objc_lookup_imp(value, sel);
        }
        if (imp) {
            if (sel[0] == 'c' && sel[4] == ':') {
                auto fn = reinterpret_cast<void* (*)(void*, const char*, void*)>(imp);
                stored = fn(value, sel, nullptr);
            } else {
                auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
                stored = fn(value, sel);
            }
        }
    }
    void** slot = reinterpret_cast<void**>(static_cast<char*>(self) + offset);
    rt_objc_storeStrong(slot, stored);
    if (copy_value && stored && stored != value) rt_release(stored);
}

void rt_objc_setProperty_nonatomic(void* self, const char* _cmd, void* value, long offset) {
    (void)_cmd;
    rt_objc_store_property_value(self, offset, value, false);
}
void rt_objc_setProperty_atomic(void* self, const char* _cmd, void* value, long offset) {
    (void)_cmd;
    rt_objc_store_property_value(self, offset, value, false);
}
void rt_objc_setProperty_nonatomic_copy(void* self, const char* _cmd, void* value, long offset) {
    (void)_cmd;
    rt_objc_store_property_value(self, offset, value, true);
}
void rt_objc_setProperty_atomic_copy(void* self, const char* _cmd, void* value, long offset) {
    (void)_cmd;
    rt_objc_store_property_value(self, offset, value, true);
}

void* rt_objc_autorelease(void* obj) {
    return obj;
}

void* rt_objc_autoreleaseReturnValue(void* obj) {
    g_tls_autoreleased_rv = obj;
    return obj;
}

void* rt_objc_retainAutoreleasedReturnValue(void* obj) {
    if (!obj) {
        g_tls_autoreleased_rv = nullptr;
        return nullptr;
    }
    if (g_tls_autoreleased_rv == obj) {
        g_tls_autoreleased_rv = nullptr;
        return obj;
    }
    g_tls_autoreleased_rv = nullptr;
    return rt_retain(obj);
}

void* rt_objc_unsafeClaimAutoreleasedReturnValue(void* obj) {
    if (g_tls_autoreleased_rv == obj) {
        g_tls_autoreleased_rv = nullptr;
    }
    return obj;
}

void* rt_objc_retainAutorelease(void* obj) {
    return rt_objc_autorelease(rt_retain(obj));
}

void* rt_objc_retainAutoreleaseReturnValue(void* obj) {
    return rt_objc_autoreleaseReturnValue(rt_retain(obj));
}

void* rt_objc_storeWeak(void** location, void* val) {
    if (!location) return nullptr;
    std::lock_guard<std::mutex> lk(g_weak_mutex);
    weak_unregister_location_locked(location);

    if (val) {
        if (is_heap_objc_object(val) && static_cast<const ObjcObject*>(val)->refcount <= 0) {
            val = nullptr;
        } else {
            g_weak_loc_to_obj[location] = val;
            g_weak_obj_to_locs[val].insert(location);
        }
    }
    *location = val;
    return val;
}

void* rt_objc_initWeak(void** location, void* val) {
    if (!location) return nullptr;
    *location = nullptr;
    return rt_objc_storeWeak(location, val);
}

void* rt_objc_loadWeakRetained(void** location) {
    if (!location) return nullptr;
    std::lock_guard<std::mutex> lk(g_weak_mutex);
    auto it = g_weak_loc_to_obj.find(location);
    if (it == g_weak_loc_to_obj.end()) return nullptr;

    void* obj = it->second;
    if (!obj || *location != obj) {
        weak_unregister_location_locked(location);
        return nullptr;
    }
    if (is_heap_objc_object(obj)) {
        auto* hdr = static_cast<ObjcObject*>(obj);
        if (hdr->refcount <= 0) {
            *location = nullptr;
            weak_unregister_location_locked(location);
            return nullptr;
        }
        rt_retain(obj);
    }
    return obj;
}

void* rt_objc_loadWeak(void** location) {
    if (!location) return nullptr;
    std::lock_guard<std::mutex> lk(g_weak_mutex);
    auto it = g_weak_loc_to_obj.find(location);
    if (it == g_weak_loc_to_obj.end()) return nullptr;

    void* obj = it->second;
    if (!obj || *location != obj) {
        weak_unregister_location_locked(location);
        return nullptr;
    }
    if (is_heap_objc_object(obj)) {
        const auto* hdr = static_cast<const ObjcObject*>(obj);
        if (hdr->refcount <= 0) {
            *location = nullptr;
            weak_unregister_location_locked(location);
            return nullptr;
        }
    }
    return obj;
}

void rt_objc_destroyWeak(void** location) {
    if (!location) return;
    rt_objc_storeWeak(location, nullptr);
}

void rt_objc_copyWeak(void** dst, void** src) {
    if (!dst) return;
    if (!src) {
        *dst = nullptr;
        return;
    }
    void* obj = rt_objc_loadWeakRetained(src);
    rt_objc_initWeak(dst, obj);
    if (obj) rt_release(obj);
}

void rt_objc_moveWeak(void** dst, void** src) {
    if (!dst || dst == src) return;
    if (!src) {
        *dst = nullptr;
        return;
    }
    std::lock_guard<std::mutex> lk(g_weak_mutex);
    weak_unregister_location_locked(dst);

    auto it = g_weak_loc_to_obj.find(src);
    if (it == g_weak_loc_to_obj.end()) {
        *src = nullptr;
        *dst = nullptr;
        return;
    }
    void* obj = it->second;
    const bool valid = obj && (*src == obj) &&
                       (!is_heap_objc_object(obj) ||
                        static_cast<const ObjcObject*>(obj)->refcount > 0);
    weak_unregister_location_locked(src);
    *src = nullptr;

    if (valid) {
        g_weak_loc_to_obj[dst] = obj;
        g_weak_obj_to_locs[obj].insert(dst);
        *dst = obj;
    } else {
        *dst = nullptr;
    }
}

// ============================================================================
// 第四部分：Xcode ARM64 快速分配与 objc_opt_* 辅助符号
// ============================================================================

void* rt_objc_alloc(void* cls) {
    if (!cls) return nullptr;
    cls = bir::objc_resolve_raw_class(cls);
    if (auto* gc = static_cast<bir::ObjcClass*>(cls); gc && gc->guest_layout) {
        void* r = objc_alloc_object(gc);
        bir_diag_log(BIR_DIAG_INFO, "objc", "alloc cls=%p name=%s guest obj=%p",
                     cls, gc->name.c_str(), r);
        return r;
    }
    if (void* imp = bir_objc_lookup_imp(cls, "alloc")) {
        void* r = reinterpret_cast<void* (*)(void*, const char*)>(imp)(cls, "alloc");
        bir_diag_log(BIR_DIAG_INFO, "objc", "alloc cls=%p name=%s via alloc imp=%p obj=%p",
                     cls, static_cast<bir::ObjcClass*>(cls)->name.c_str(), imp, r);
        return r;
    }
    void* r = objc_alloc_object(static_cast<ObjcClass*>(cls));
    bir_diag_log(BIR_DIAG_INFO, "objc", "alloc cls=%p name=%s default obj=%p",
                 cls, static_cast<bir::ObjcClass*>(cls)->name.c_str(), r);
    return r;
}

void* rt_objc_alloc_init(void* cls) {
    void* obj = rt_objc_alloc(cls);
    if (!obj) return nullptr;
    if (void* imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(imp)(obj, "init");
    }
    return obj;
}

void* rt_objc_opt_new(void* cls) {
    if (!cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(cls, "new")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(imp)(cls, "new");
    }
    return rt_objc_alloc_init(cls);
}

void* rt_objc_opt_self(void* obj) {
    return obj;
}

void* rt_objc_opt_class(void* obj) {
    if (!is_heap_objc_object(obj)) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_method_mutex);
        if (ObjcClass* target = unwrap_metaclass_locked(obj)) {
            return target;
        }
    }
    auto* hdr = static_cast<ObjcObject*>(obj);
    if (is_root_metaclass_obj(hdr->isa)) {
        return obj;
    }
    if (ObjcClass* resolved = objc_class_from_pointer(hdr->isa)) return resolved;
    return hdr->isa;
}

int rt_objc_opt_isKindOfClass(void* obj, void* cls) {
    if (!obj || !cls) return 0;
    for (void* cur = rt_object_getClass(obj); cur; cur = rt_class_getSuperclass(cur)) {
        if (cur == cls) return 1;
        // 避免根元类 -> 根类 -> nullptr 之外的潜在环路
        if (cur == rt_class_getSuperclass(cur)) break;
    }
    return 0;
}

int rt_objc_opt_respondsToSelector(void* obj, const char* sel) {
    if (!obj || !sel) return 0;
    return bir_objc_lookup_imp(obj, sel) != nullptr ? 1 : 0;
}

} // namespace
} // namespace bir

extern "C" void bir_objc_clear_deallocating(void* obj) {
    bir::clear_deallocating_object(obj);
}

extern "C" void* bir_resolve_objc_ext_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    // 1. Associated Objects
    if (strcmp(s, "objc_setAssociatedObject") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_setAssociatedObject);
    if (strcmp(s, "objc_getAssociatedObject") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_getAssociatedObject);
    if (strcmp(s, "objc_removeAssociatedObjects") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_removeAssociatedObjects);

    // 2. Dynamic Reflection & Method Swizzling
    if (strcmp(s, "class_getInstanceMethod") == 0)
        return reinterpret_cast<void*>(bir::rt_class_getInstanceMethod);
    if (strcmp(s, "class_getClassMethod") == 0)
        return reinterpret_cast<void*>(bir::rt_class_getClassMethod);
    if (strcmp(s, "method_getImplementation") == 0)
        return reinterpret_cast<void*>(bir::rt_method_getImplementation);
    if (strcmp(s, "method_setImplementation") == 0)
        return reinterpret_cast<void*>(bir::rt_method_setImplementation);
    if (strcmp(s, "method_exchangeImplementations") == 0)
        return reinterpret_cast<void*>(bir::rt_method_exchangeImplementations);
    if (strcmp(s, "class_replaceMethod") == 0)
        return reinterpret_cast<void*>(bir::rt_class_replaceMethod);
    if (strcmp(s, "method_getName") == 0)
        return reinterpret_cast<void*>(bir::rt_method_getName);
    if (strcmp(s, "method_getTypeEncoding") == 0)
        return reinterpret_cast<void*>(bir::rt_method_getTypeEncoding);
    if (strcmp(s, "class_getSuperclass") == 0)
        return reinterpret_cast<void*>(bir::rt_class_getSuperclass);
    if (strcmp(s, "class_getName") == 0)
        return reinterpret_cast<void*>(bir::rt_class_getName);
    if (strcmp(s, "class_isMetaClass") == 0)
        return reinterpret_cast<void*>(bir::rt_class_isMetaClass);
    if (strcmp(s, "class_getMethodImplementation") == 0)
        return reinterpret_cast<void*>(bir::rt_class_getMethodImplementation);
    if (strcmp(s, "class_respondsToSelector") == 0)
        return reinterpret_cast<void*>(bir::rt_class_respondsToSelector);
    if (strcmp(s, "class_getInstanceSize") == 0)
        return reinterpret_cast<void*>(bir::rt_class_getInstanceSize);
    if (strcmp(s, "object_getClass") == 0)
        return reinterpret_cast<void*>(bir::rt_object_getClass);
    if (strcmp(s, "object_setClass") == 0)
        return reinterpret_cast<void*>(bir::rt_object_setClass);
    if (strcmp(s, "object_getClassName") == 0)
        return reinterpret_cast<void*>(bir::rt_object_getClassName);
    if (strcmp(s, "sel_getName") == 0)
        return reinterpret_cast<void*>(bir::rt_sel_getName);
    if (strcmp(s, "sel_isEqual") == 0)
        return reinterpret_cast<void*>(bir::rt_sel_isEqual);
    if (strcmp(s, "objc_lookUpClass") == 0 || strcmp(s, "objc_getRequiredClass") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_lookUpClass);
    if (strcmp(s, "objc_getMetaClass") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_getMetaClass);

    // 3. ARC Weak Reference Table, Property Accessors & Fast ARC Helpers
    if (strcmp(s, "objc_storeStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_storeStrong);
    if (strcmp(s, "objc_getProperty") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_getProperty);
    if (strcmp(s, "objc_setProperty_nonatomic") == 0 ||
        strcmp(s, "objc_setProperty_atomic") == 0)
        return reinterpret_cast<void*>(
            strcmp(s, "objc_setProperty_nonatomic") == 0
                ? bir::rt_objc_setProperty_nonatomic
                : bir::rt_objc_setProperty_atomic);
    if (strcmp(s, "objc_setProperty_nonatomic_copy") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_setProperty_nonatomic_copy);
    if (strcmp(s, "objc_setProperty_atomic_copy") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_setProperty_atomic_copy);
    if (strcmp(s, "objc_retainAutoreleasedReturnValue") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_retainAutoreleasedReturnValue);
    if (strcmp(s, "objc_autoreleaseReturnValue") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_autoreleaseReturnValue);
    if (strcmp(s, "objc_unsafeClaimAutoreleasedReturnValue") == 0 ||
        strcmp(s, "objc_claimAutoreleasedReturnValue") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_unsafeClaimAutoreleasedReturnValue);
    if (strcmp(s, "objc_autorelease") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_autorelease);
    if (strcmp(s, "objc_retainAutorelease") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_retainAutorelease);
    if (strcmp(s, "objc_retainAutoreleaseReturnValue") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_retainAutoreleaseReturnValue);
    if (strcmp(s, "objc_destructInstance") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_destructInstance);
    if (strcmp(s, "objc_initWeak") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_initWeak);
    if (strcmp(s, "objc_storeWeak") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_storeWeak);
    if (strcmp(s, "objc_loadWeakRetained") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_loadWeakRetained);
    if (strcmp(s, "objc_loadWeak") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_loadWeak);
    if (strcmp(s, "objc_destroyWeak") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_destroyWeak);
    if (strcmp(s, "objc_copyWeak") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_copyWeak);
    if (strcmp(s, "objc_moveWeak") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_moveWeak);

    // 4. Xcode ARM64 Fast Alloc & objc_opt_* Helpers
    if (strcmp(s, "objc_alloc") == 0 || strcmp(s, "objc_allocWithZone") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_alloc);
    if (strcmp(s, "objc_alloc_init") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_alloc_init);
    if (strcmp(s, "objc_opt_new") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_opt_new);
    if (strcmp(s, "objc_opt_self") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_opt_self);
    if (strcmp(s, "objc_opt_class") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_opt_class);
    if (strcmp(s, "objc_opt_isKindOfClass") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_opt_isKindOfClass);
    if (strcmp(s, "objc_opt_respondsToSelector") == 0)
        return reinterpret_cast<void*>(bir::rt_objc_opt_respondsToSelector);

    return nullptr;
}
