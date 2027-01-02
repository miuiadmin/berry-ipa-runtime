// 洁净室 Objective-C 2.0 运行时核心（libobjc.A.dylib）：类注册、SEL 驻留、IMP 查找、ARC 计数
#include "bir/diag.h"
#include "bir/low_alloc.h"
#include "bir/objc.h"

#include <stdlib.h>
#include <string.h>
#include <cstring>
#include <new>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <mutex>

extern "C" int bir_is_block_ptr(void* blk);
extern "C" void* bir_objc_block_copy_imp(void* blk, const char* sel);
extern "C" void* bir_objc_block_identity_imp(void* blk, const char* sel);

extern "C" bool bir_foundation_cleanup_container(void* obj, uint32_t kind);
extern "C" bool bir_collections_cleanup_container(void* obj, uint32_t kind);
extern "C" void bir_swift_low_retain(void* obj);
extern "C" void bir_swift_low_release(void* obj);

// 规范地址分配器：guest Swift 编译器用 bit63 判定 ObjC tagged pointer，并在
// objc_release 前执行 `and x0, x0, #0x7fffffffffffffff` 清 bit63。Android scudo
// 堆指针带 top-byte 0xB4（bit63=1），清零后会变成 0x34... 破坏指针身份/引用计数。
// 这里在 malloc 块前放 16 字节头保存原始指针，返回 top-byte=0 的规范指针（TBI 下
// 与原始地址等价），释放时取回头部里的原始 malloc 指针。主机/x86 上 top-byte=0，
// 行为等同普通 malloc。
namespace {
constexpr uintptr_t kBirCanonHeaderMagic = 0xB1C0A110C0DE1234ull;
struct BirCanonHeader { uintptr_t raw; uint64_t magic; };
constexpr size_t kBirCanonHeaderSize = sizeof(BirCanonHeader);

inline void* bir_canon_alloc_impl(size_t size, size_t align, bool zero) {
    if (align < 16u) align = 16u;
    if (size == 0u) size = 1u;
    if (size > static_cast<size_t>(-1) - align - kBirCanonHeaderSize) return nullptr;
    void* raw = std::malloc(size + align + kBirCanonHeaderSize);
    if (!raw) return nullptr;
    uintptr_t raw_addr = reinterpret_cast<uintptr_t>(raw);
    uintptr_t base = (raw_addr + kBirCanonHeaderSize + align - 1u) &
                     ~(static_cast<uintptr_t>(align) - 1u);
    auto* hdr = reinterpret_cast<BirCanonHeader*>(base - kBirCanonHeaderSize);
    hdr->raw = raw_addr;
    hdr->magic = kBirCanonHeaderMagic;
    void* user = reinterpret_cast<void*>(base);
    if (zero) std::memset(user, 0, size);
    uintptr_t out = base;
    if ((out >> 56) != 0u) out &= 0x00FFFFFFFFFFFFFFull;
    return reinterpret_cast<void*>(out);
}

inline void bir_canon_free_impl(void* p) {
    if (!p) return;
    uintptr_t up = reinterpret_cast<uintptr_t>(p);
    if ((up >> 56) != 0u) up &= 0x00FFFFFFFFFFFFFFull;
    auto* hdr = reinterpret_cast<BirCanonHeader*>(up - kBirCanonHeaderSize);
    if (hdr->magic != kBirCanonHeaderMagic) return;
    uintptr_t raw = hdr->raw;
    hdr->magic = 0;
    std::free(reinterpret_cast<void*>(raw));
}
} // namespace

namespace bir {
namespace {

std::unordered_map<std::string, ObjcClass*> g_classes;
std::unordered_map<std::string, const char*> g_selectors;
std::unordered_map<const void*, ObjcClass*> g_raw_class_map; // guest 静态 ObjC 类对象/metaclass -> 运行时 ObjcClass*
std::unordered_map<const void*, const void*> g_isa_to_swift_meta; // 运行时 ObjcClass* -> guest 原始 Swift/ObjC 类对象
std::unordered_map<const void*, ObjcClass*> g_class_by_pointer; // 运行时 ObjcClass* -> 自身（O(1) 反查）
ObjcClass* g_meta_root = nullptr;

std::mutex g_miss_log_mu;
std::unordered_set<std::string> g_miss_log_seen;
void log_objc_selector_miss(const char* cls, const char* sel, void* obj) {
    if (!sel) return;
    std::string key = cls ? cls : "(null)";
    key.push_back('|');
    key += sel;
    {
        std::lock_guard<std::mutex> lk(g_miss_log_mu);
        if (!g_miss_log_seen.insert(key).second) return;
    }
    bir_diag_log(BIR_DIAG_WARN, "objc", "miss cls=%s sel=%s obj=%p",
                 key.c_str(), sel, obj);
}

// 真实 guest ObjC/Swift 对象旁路引用计数：实例内存 +8 起是 guest 属性，不能与内部 ObjcObject 头混用。
std::mutex g_guest_ref_mu;
std::unordered_map<const void*, int> g_guest_refcounts;
std::unordered_set<const void*> g_freed_guest_objs;

// Swift 代码在 objc_release 前会 and ~0x8000000000000000 清除 bit63；
// Android scudo 堆指针本身带 top byte 0xB4（bit63=1），清除位后变成 0x34...
// 这里把清除 bit63 的对象指针还原成原始 0xB4 指针，保证旁路引用计数表与 free 一致。
void* canonical_guest_objptr(void* obj) {
    if (!obj) return obj;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if ((bits & 7u) != 0u) return obj;
    const uintptr_t top = bits >> 56;
    if (top == 0u || top == 0xB4u || top > 0x7Fu) return obj;
    if (top == 0x34u) {
        // 0xb4... 清 bit63 后的结果（bionic malloc 旧指针）；还原原始 tagged 指针。
        return reinterpret_cast<void*>((bits & 0x00FFFFFFFFFFFFFFull) | 0xB400000000000000ull);
    }
    const uintptr_t cand_bits = (bits & 0x00FFFFFFFFFFFFFFull) | 0xB400000000000000ull;
    void* cand = reinterpret_cast<void*>(cand_bits);
    std::lock_guard<std::mutex> lk(g_guest_ref_mu);
    const bool have_cand = g_guest_refcounts.find(cand) != g_guest_refcounts.end() ||
                           g_freed_guest_objs.find(cand) != g_freed_guest_objs.end();
    if (have_cand) return cand;
    return obj;
}

bool is_freed_guest_obj(const void* obj) {
    std::lock_guard<std::mutex> lk(g_guest_ref_mu);
    return g_freed_guest_objs.find(obj) != g_freed_guest_objs.end();
}

void guest_ref_register(void* obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> lk(g_guest_ref_mu);
    g_freed_guest_objs.erase(obj);
    g_guest_refcounts[obj] = 1;
}

bool guest_ref_retain(void* obj) {
    std::lock_guard<std::mutex> lk(g_guest_ref_mu);
    auto it = g_guest_refcounts.find(obj);
    if (it == g_guest_refcounts.end()) return false;
    ++it->second;
    return true;
}

// 返回 true 表示命中旁路表；若引用计数归零则 *zero=true 并移除条目
bool guest_ref_release(void* obj, bool* zero) {
    if (zero) *zero = false;
    std::lock_guard<std::mutex> lk(g_guest_ref_mu);
    auto it = g_guest_refcounts.find(obj);
    if (it == g_guest_refcounts.end()) return false;
    --it->second;
    if (it->second <= 0) {
        g_freed_guest_objs.insert(obj);
        g_guest_refcounts.erase(it);
        if (zero) *zero = true;
    }
    return true;
}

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
    if (!obj) return nullptr;
    obj = canonical_guest_objptr(obj);
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    // ObjC tagged pointer / Swift small string 等带低位标记的指针：ARC retain 是 no-op。
    if (bits < 0x10000u || (bits & 7u) != 0u) return obj;
    if (is_freed_guest_obj(obj)) return obj;
    // ObjC block 不是 ObjcObject 布局（首字为 _NSConcrete*Block isa），ARC retain/release 必须旁路。
    if (bir_is_block_ptr(obj)) return obj;
    if (guest_ref_retain(obj)) return obj;
    if (bir::low_contains(obj)) {
        bir_swift_low_retain(obj);
        return obj;
    }
    static_cast<ObjcObject*>(obj)->refcount++;
    return obj;
}
void darwin_objc_release(void* obj) {
    if (!obj) return;
    obj = canonical_guest_objptr(obj);
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if (bits < 0x10000u || (bits & 7u) != 0u) return;  // tagged pointer: no-op
    if (is_freed_guest_obj(obj)) {
        bir_diag_log(BIR_DIAG_WARN, "objc", "release-tombstone obj=%p ra=%p",
                     obj, __builtin_return_address(0));
        return;
    }
    if (bir_is_block_ptr(obj)) return;
    bool zero = false;
    if (guest_ref_release(obj, &zero)) {
        if (zero) {
            bir_objc_clear_deallocating(obj);
            bir_canon_free_impl(obj);
        }
        return;
    }
    if (bir::low_contains(obj)) {
        bir_swift_low_release(obj);
        return;
    }
    auto* h = static_cast<ObjcObject*>(obj);
    if (h->refcount < 1000000 && --h->refcount <= 0) {
        bir_diag_log(BIR_DIAG_WARN, "objc", "release-free obj=%p isa=%p kind=%u rc=%d cls=%s ra=%p",
                     obj, (void*)h->isa, h->kind, h->refcount,
                     objc_class_from_pointer(h->isa) ? objc_class_from_pointer(h->isa)->name.c_str() : "(unknown)",
                     __builtin_return_address(0));
        bir_objc_clear_deallocating(obj);
        if (h->kind == 1) delete static_cast<BirStringObj*>(obj);
        else if (h->kind == 2) delete static_cast<BirColorObj*>(obj);
        else if (h->kind == 3) delete static_cast<BirViewObj*>(obj);
        else {
            bool cleaned = bir_foundation_cleanup_container(obj, h->kind);
            if (!cleaned) cleaned = bir_collections_cleanup_container(obj, h->kind);
            if (!cleaned) bir_canon_free_impl(obj);
        }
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
    g_class_by_pointer[g_meta_root] = g_meta_root;

    ObjcClass* nsObj = objc_register_builtin_class("NSObject", nullptr);
    objc_add_class_method(nsObj, "alloc", reinterpret_cast<void*>(imp_alloc));
    objc_add_class_method(nsObj, "new", reinterpret_cast<void*>(imp_new));
    objc_add_instance_method(nsObj, "init", reinterpret_cast<void*>(imp_init));
}

void* objc_get_class(const char* name) { return darwin_objc_getClass(name); }

extern "C" const char* bir_debug_class_name_for_isa(const void* isa) {
    ObjcClass* cls = objc_class_from_pointer(const_cast<void*>(isa));
    return cls ? cls->name.c_str() : nullptr;
}

ObjcClass* objc_class_from_pointer(void* ptr) {
    if (!ptr) return nullptr;
    auto self_it = g_class_by_pointer.find(ptr);
    if (self_it != g_class_by_pointer.end()) return self_it->second;
    auto raw_it = g_raw_class_map.find(ptr);
    if (raw_it != g_raw_class_map.end()) return raw_it->second;
    return nullptr;
}

int bir_objc_is_tracked_guest_object(const void* obj) {
    if (!obj) return 0;
    std::lock_guard<std::mutex> lk(g_guest_ref_mu);
    if (g_guest_refcounts.find(obj) != g_guest_refcounts.end()) return 1;
    if (g_freed_guest_objs.find(obj) != g_freed_guest_objs.end()) return 1;
    return 0;
}

ObjcClass* objc_class_from_isa(const void* isa) {
    return objc_class_from_pointer(const_cast<void*>(isa));
}

void objc_register_raw_class_objects(const void* raw_class, const void* raw_meta, ObjcClass* cls) {
    if (!cls) return;
    if (raw_class) {
        g_raw_class_map[raw_class] = cls;
        cls->raw_class_obj = raw_class;
        g_isa_to_swift_meta[cls] = raw_class;
    }
    if (raw_meta && raw_meta != raw_class) g_raw_class_map[raw_meta] = cls;
}

void* objc_swift_metadata_for_isa(const void* isa) {
    if (!isa) return nullptr;
    ObjcClass* cls = nullptr;
    auto self_it = g_class_by_pointer.find(isa);
    if (self_it != g_class_by_pointer.end()) {
        cls = self_it->second;
    } else {
        auto raw_it = g_raw_class_map.find(isa);
        if (raw_it != g_raw_class_map.end()) cls = raw_it->second;
    }
    if (cls) {
        if (cls->raw_class_obj) return const_cast<void*>(cls->raw_class_obj);
        if (cls->swift_meta_override) return cls->swift_meta_override;
        return cls;
    }
    auto it = g_isa_to_swift_meta.find(isa);
    if (it != g_isa_to_swift_meta.end()) return const_cast<void*>(it->second);
    return const_cast<void*>(isa);
}

void* objc_resolve_raw_class(const void* ptr) {
    if (!ptr) return nullptr;
    auto it = g_raw_class_map.find(ptr);
    if (it != g_raw_class_map.end()) return it->second;
    return const_cast<void*>(ptr);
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
    g_class_by_pointer[c] = c;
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

enum class GuestBaseLayout { None, View, ViewController };

GuestBaseLayout detect_guest_base_layout(const ObjcClass* cls) {
    if (!cls) return GuestBaseLayout::None;
    for (const ObjcClass* c = cls->superclass; c; c = c->superclass) {
        if (!c->name.empty()) {
            if (c->name == "UIView") return GuestBaseLayout::View;
            if (c->name == "UIViewController") return GuestBaseLayout::ViewController;
        }
    }
    return GuestBaseLayout::None;
}

size_t base_layout_size(GuestBaseLayout kind) {
    switch (kind) {
        case GuestBaseLayout::View: return sizeof(BirViewObj);
        case GuestBaseLayout::ViewController: return sizeof(BirViewControllerObj);
        default: return 0u;
    }
}

struct SwiftFieldInfo {
    uint32_t off_words = 0u;
    uint32_t num_fields = 0u;
    size_t max_field_off = 0u;
    bool ok = false;
};

SwiftFieldInfo probe_swift_class_fields(const void* raw_class_obj) {
    SwiftFieldInfo info;
    if (!raw_class_obj) return info;
    const uint8_t* raw = static_cast<const uint8_t*>(raw_class_obj);
    // Swift class metadata 的 descriptor 指针位于 +0x40（非泛型类）
    const void* desc_ptr = nullptr;
    memcpy(&desc_ptr, raw + 0x40, sizeof(desc_ptr));
    if (!desc_ptr || !bir_diag_is_module_address(desc_ptr)) return info;
    uint32_t flags = 0u, num_fields = 0u, off_words = 0u;
    memcpy(&flags, static_cast<const uint8_t*>(desc_ptr), sizeof(flags));
    if ((flags & 0x1Fu) != 0x10u) return info;
    memcpy(&num_fields, static_cast<const uint8_t*>(desc_ptr) + 0x24, sizeof(num_fields));
    memcpy(&off_words, static_cast<const uint8_t*>(desc_ptr) + 0x28, sizeof(off_words));
    // off_words 是 class metadata 内字段偏移向量相对 metadata 地址点的 word 偏移，
    // 带大 vtable 的 Swift 类可达 0x100+；只需保证在模块映射范围内。
    if (off_words < 8u || off_words > 0x1000u || num_fields > 256u) return info;
    const void* vec = raw + static_cast<size_t>(off_words) * 8u;
    if (!bir_diag_is_module_address(vec)) return info;
    const size_t vec_size = static_cast<size_t>(num_fields) * sizeof(uint64_t);
    info.off_words = off_words;
    info.num_fields = num_fields;
    if (vec_size > 0u && !bir_diag_is_module_address(static_cast<const uint8_t*>(vec) + vec_size - 1)) {
        return info;
    }
    size_t maxoff = 0u;
    bool have = false;
    for (uint32_t i = 0; i < num_fields; ++i) {
        uint64_t off = 0u;
        memcpy(&off, static_cast<const uint8_t*>(vec) + i * sizeof(uint64_t), sizeof(off));
        if (off > maxoff && off < (1ull << 24)) { maxoff = static_cast<size_t>(off); have = true; }
    }
    info.max_field_off = maxoff;
    info.ok = have || num_fields == 0u;
    return info;
}

// 计算并缓存 guest 类的真实运行期布局：
// - ObjC 静态 ro 的 instanceStart/instanceSize 以及 Swift 字段偏移向量都可能是
//   “相对已知父类布局”的编译期占位；Swift/ObjC 运行时会为整条继承链加上
//   父类实际大小与假设基址之差。
// - Swift 子类如果继续继承 Swift 类，静态字段偏移已累积父类静态布局，因此
//   整条 Swift 链共享同一个 shift。
struct GuestLayoutInfo {
    size_t shift = 0u;
    size_t total_size = 0u;
    bool is_swift = false;
    bool computed = false;
    bool applied = false;
};

namespace {
std::recursive_mutex g_guest_layout_mu;
std::unordered_map<const ObjcClass*, GuestLayoutInfo> g_guest_layout_cache;

bool read_raw_class_ro_metrics(const ObjcClass* cls, uint32_t* out_start, uint32_t* out_size) {
    if (!cls || !cls->raw_class_obj) return false;
    const uint8_t* raw = static_cast<const uint8_t*>(cls->raw_class_obj);
    uint64_t data_bits = 0u;
    memcpy(&data_bits, raw + 0x20, sizeof(data_bits));
    const uint8_t* ro = reinterpret_cast<const uint8_t*>(data_bits & ~7ull);
    if (!bir_diag_is_module_address(ro)) return false;
    uint32_t istart = 0u, isize = 0u;
    memcpy(&istart, ro + 4, sizeof(istart));
    memcpy(&isize, ro + 8, sizeof(isize));
    if (istart == 0u || isize == 0u || isize > (1u << 20)) return false;
    if (out_start) *out_start = istart;
    if (out_size) *out_size = isize;
    return true;
}

void apply_guest_metadata_shift(ObjcClass* cls, size_t shift, const SwiftFieldInfo& fi,
                                GuestBaseLayout base_kind) {
    if (!cls || !cls->raw_class_obj || !cls->guest_layout) return;
    uint8_t* raw = const_cast<uint8_t*>(static_cast<const uint8_t*>(cls->raw_class_obj));
    // 1) Swift 自身字段偏移向量（只对当前类自己的 field descriptor 项）
    if (shift > 0u && fi.ok && fi.num_fields > 0u) {
        for (uint32_t i = 0; i < fi.num_fields; ++i) {
            const size_t slot = static_cast<size_t>(fi.off_words) * 8u + i * sizeof(uint64_t);
            uint64_t off = 0u;
            memcpy(&off, raw + slot, sizeof(off));
            if (off < (1ull << 24)) {
                off += shift;
                memcpy(raw + slot, &off, sizeof(off));
            }
        }
    }
    // 2) guest 静态 ObjC ivar 偏移变量（当前类自己的 ro->ivars）
    //    ivar offset 是 32 位 int（ARM64 ldrsw），必须按 4 字节读写，不能读 8 字节。
    if (shift > 0u) {
        uint64_t data_bits = 0u;
        memcpy(&data_bits, raw + 0x20, sizeof(data_bits));
        const uint8_t* ro = reinterpret_cast<const uint8_t*>(data_bits & ~7ull);
        if (bir_diag_is_module_address(ro)) {
            const uint8_t* ivars = nullptr;
            memcpy(&ivars, ro + 0x30, sizeof(ivars));
            if (ivars && bir_diag_is_module_address(ivars)) {
                uint32_t entsz = 0u, cnt = 0u;
                memcpy(&entsz, ivars, 4);
                memcpy(&cnt, ivars + 4, 4);
                const uint32_t stride = (entsz & 0xffffu) ? (entsz & 0xffffu) : 32u;
                if (cnt <= 512u && stride >= 16u) {
                    for (uint32_t i = 0; i < cnt; ++i) {
                        const uint8_t* ent = ivars + 8 + static_cast<size_t>(i) * stride;
                        uint8_t* offptr = nullptr;
                        memcpy(&offptr, ent, sizeof(offptr));
                        if (!offptr || !bir_diag_is_module_address(offptr)) continue;
                        int32_t offval = 0;
                        memcpy(&offval, offptr, sizeof(offval));
                        if (offval >= 0 && offval < (1 << 24)) {
                            int32_t shifted = offval + static_cast<int32_t>(shift);
                            memcpy(offptr, &shifted, sizeof(shifted));
                        }
                    }
                }
            }
        }
    }
    // 3) 生成带正确 Prologue(-8 VWT + metadata) 的 Swift metadata 副本，
    //    供 swift runtime 路径查询；guest 对象 isa 仍用 raw_class_obj 以保留完整 vtable。
    if (!cls->swift_meta_override && (fi.ok || base_kind != GuestBaseLayout::None)) {
        size_t copy_len = 0x100u;
        if (fi.ok && fi.off_words > 0u) {
            const size_t end = (static_cast<size_t>(fi.off_words) + fi.num_fields) * 8u + 64u;
            if (end > copy_len) copy_len = end;
            if (copy_len > 0x1000u) copy_len = 0x1000u;
        }
        void* base = bir::low_alloc(copy_len + 8u, 16u);
        if (base) {
            uint8_t* mem = static_cast<uint8_t*>(base) + 8u;
            uint64_t vwt = 0u;
            memcpy(&vwt, raw - 8u, sizeof(vwt));
            memcpy(base, &vwt, sizeof(vwt));
            memcpy(mem, raw, copy_len);
            cls->swift_meta_override = mem;
            g_raw_class_map[mem] = cls;
        }
    }
}

GuestLayoutInfo compute_guest_layout_locked(ObjcClass* cls) {
    auto it = g_guest_layout_cache.find(cls);
    if (it != g_guest_layout_cache.end() && it->second.computed) return it->second;
    auto& slot = g_guest_layout_cache[cls];
    if (slot.computed) return slot;
    // 防递归环
    slot.computed = true;

    uint32_t istart = 0u, isize = 0u;
    if (!cls || !cls->guest_layout || !cls->raw_class_obj ||
        !read_raw_class_ro_metrics(cls, &istart, &isize)) {
        size_t fallback = (cls && cls->extra_bytes) ? static_cast<size_t>(cls->extra_bytes) : 0u;
        if (fallback < 8u) fallback = 8u;
        slot.shift = 0u;
        slot.total_size = fallback;
        return slot;
    }

    const GuestBaseLayout base_kind = detect_guest_base_layout(cls);
    const SwiftFieldInfo fi = probe_swift_class_fields(cls->raw_class_obj);
    const bool cls_is_swift = fi.ok;
    size_t shift = 0u;
    ObjcClass* sup = cls->superclass;
    if (sup && sup->guest_layout && sup->raw_class_obj) {
        GuestLayoutInfo sup_info = compute_guest_layout_locked(sup);
        if (cls_is_swift && sup_info.is_swift) {
            // Swift 子类继承 Swift 父类：静态字段偏移已经按父类静态布局累积，
            // 整条 Swift 链共享父类的 runtime shift（避免对齐 padding 被重复计算）。
            shift = sup_info.shift;
        } else {
            // 子类第一个 Swift/ObjC 布局段从对齐后的父类实际大小开始。
            size_t parent_end = sup_info.total_size;
            parent_end = (parent_end + 7u) & ~7u;
            if (parent_end > istart) shift = parent_end - istart;
        }
    } else if (base_kind != GuestBaseLayout::None) {
        size_t base_sz = base_layout_size(base_kind);
        base_sz = (base_sz + 7u) & ~7u;
        if (base_sz > istart) shift = base_sz - istart;
    }

    // ro.instanceSize 已经是静态布局的精确终点（最后字段起点+size），
    // 不能用 max_field_off+8 估算，否则会每级继承多放大 shift。
    size_t total = static_cast<size_t>(isize) + shift;
    if (total < 8u) total = 8u;
    slot.is_swift = cls_is_swift;

    slot.shift = shift;
    slot.total_size = total;
    if (!slot.applied) {
        apply_guest_metadata_shift(cls, shift, fi, base_kind);
        slot.applied = true;
    }
    bir_diag_log(BIR_DIAG_INFO, "objc",
                 "layout %s istart=%u isize=%u shift=%zu total=%zu fi_ok=%d nf=%u ow=%u",
                 cls->name.c_str(), istart, isize, shift, total,
                 fi.ok ? 1 : 0, fi.num_fields, fi.off_words);
    return slot;
}

} // namespace (anonymous re-open later)

GuestLayoutInfo compute_guest_layout(ObjcClass* cls) {
    std::lock_guard<std::recursive_mutex> lk(g_guest_layout_mu);
    return compute_guest_layout_locked(cls);
}

size_t objc_class_total_size(const ObjcClass* cls) {
    if (!cls) return 0u;
    if (!cls->guest_layout) return sizeof(ObjcObject) + cls->extra_bytes;
    GuestLayoutInfo info = compute_guest_layout(const_cast<ObjcClass*>(cls));
    size_t total = info.total_size ? info.total_size : (sizeof(ObjcObject) + cls->extra_bytes);
    return (total + 7u) & ~7u;
}

void* objc_alloc_object(ObjcClass* cls) {
    if (!cls) return nullptr;
    if (cls->guest_layout) {
        // guest ObjC/Swift 实例：首字为 isa；若继承自内建 UIKit 基础类，则使用 C++ 基类布局。
        // 字段偏移通过 compute_guest_layout 递归修正整条继承链，
        // 避免非 Swift/ObjC 父类字段与 Swift 子类字段重叠。
        const GuestBaseLayout base_kind = detect_guest_base_layout(cls);
        GuestLayoutInfo layout = compute_guest_layout(cls);
        const SwiftFieldInfo fi = probe_swift_class_fields(cls->raw_class_obj);
        size_t sz = layout.total_size ? layout.total_size : (cls->extra_bytes + 64u);
        if (detect_guest_base_layout(cls) != GuestBaseLayout::None) {
            const size_t base_sz = base_layout_size(base_kind);
            if (sz < base_sz) sz = base_sz;
        }
        sz += 64u;
        auto* raw_mem = bir_canon_alloc_impl(sz, 16u, true);
        if (!raw_mem) return nullptr;
        auto* o = static_cast<ObjcObject*>(raw_mem);
        if (base_kind == GuestBaseLayout::View) {
            new (raw_mem) BirViewObj();
        } else if (base_kind == GuestBaseLayout::ViewController) {
            new (raw_mem) BirViewControllerObj();
        }
        void* isa_for_obj = cls;
        if (cls->raw_class_obj && cls->name.compare(0, 3, "_Tt") == 0) {
            // 真实 Swift 类实例的 isa 必须是 guest Swift class metadata，
            // 供 Swift 代码通过 isaMask + vtable 槽偏移做直接派发；
            // 不能用仅复制 0x100 字节的 swift_meta_override（会丢 vtable）。
            isa_for_obj = const_cast<void*>(cls->raw_class_obj);
        } else if (cls->swift_meta_override) {
            isa_for_obj = cls->swift_meta_override;
        }
        o->isa = static_cast<ObjcClass*>(isa_for_obj);
        if (base_kind != GuestBaseLayout::None) {
            o->refcount = 1;
            o->kind = 0;
        }
        // base=None 的 guest 对象：+8 起即首个 ivar，不能占用 refcount/kind 槽位；
        // 引用计数完全走 guest_ref_* 旁路表。
        guest_ref_register(o);
        bir_diag_log(BIR_DIAG_INFO, "objc",
                     "guest_alloc name=%s super=%s base=%d size=%zu total=%zu shift=%zu fi_ok=%d nf=%u ow=%u maxoff=%zu obj=%p",
                     cls->name.c_str(),
                     cls->superclass ? cls->superclass->name.c_str() : "(nil)",
                     static_cast<int>(base_kind), sz, layout.total_size, layout.shift,
                     fi.ok ? 1 : 0, fi.num_fields, fi.off_words, fi.max_field_off, o);
        return o;
    }
    if (cls->name == "NSString") { auto* s = new BirStringObj(); s->hdr.isa = cls; s->hdr.kind = 1; return s; }
    if (cls->name == "UIColor")  { auto* c = new BirColorObj();  c->hdr.isa = cls; c->hdr.kind = 2; return c; }
    const GuestBaseLayout builtin_base = detect_guest_base_layout(cls);
    const bool builtin_is_view =
        cls->name == "UIView" || builtin_base == GuestBaseLayout::View ||
        cls->name == "UIWindow" || cls->name == "UILabel" ||
        cls->name == "UIImageView" || cls->name == "UIControl" || cls->name == "UIButton" ||
        cls->name == "UIScrollView" || cls->name == "UITableView" ||
        cls->name == "UITableViewCell" ||
        cls->name == "UICollectionView" || cls->name == "UICollectionViewCell" ||
        cls->name == "UISegmentedControl" || cls->name == "UISlider" ||
        cls->name == "UIProgressView" ||
        cls->name == "UITextField" || cls->name == "UISwitch" ||
        cls->name == "UIActivityIndicatorView" || cls->name == "WKWebView" ||
        cls->name == "UIStackView" || cls->name == "MKMapView";
    if (builtin_is_view) {
        auto* v = new BirViewObj(); v->hdr.isa = cls; v->hdr.kind = 3; return v;
    }
    auto* o = static_cast<ObjcObject*>(bir_canon_alloc_impl(sizeof(ObjcObject) + cls->extra_bytes, 16u, true));
    o->isa = cls; o->refcount = 1;
    return o;
}

extern "C" int bir_objc_guest_retain(void* obj) {
    if (obj) obj = canonical_guest_objptr(obj);
    uintptr_t b20 = 0, a20 = 0;
    asm volatile("mov %0, x20" : "=r"(b20));
    int r = guest_ref_retain(obj) ? 1 : 0;
    asm volatile("mov %0, x20" : "=r"(a20));
    if (b20 != a20) bir_diag_log(BIR_DIAG_WARN, "abi", "guestretain clobber x20 %p -> %p", reinterpret_cast<void*>(b20), reinterpret_cast<void*>(a20));
    return r;
}
extern "C" int bir_objc_guest_release(void* obj) {
    if (!obj) return 0;
    obj = canonical_guest_objptr(obj);
    bool zero = false;
    if (!guest_ref_release(obj, &zero)) return 0;
    if (zero) {
        bir_diag_log(BIR_DIAG_INFO, "objc", "guest_free obj=%p", obj);
        bir_objc_clear_deallocating(obj);
        bir_canon_free_impl(obj);
    }
    return 1;
}

void* objc_rt_retain(void* obj) { return darwin_objc_retain(obj); }
void  objc_rt_release(void* obj) { darwin_objc_release(obj); }

} // namespace bir

#ifndef BIR_ARCH_ARM64
// 非 ARM64 主机编译单测时的占位声明（真实 ARM64 平台由 objc_msg_arm64.S 提供）
extern "C" void bir_objc_msgSend() {}
extern "C" void bir_objc_msgSendSuper2() {}
#endif

extern "C" void* bir_objc_super_default_init(void* self) { return self; }

extern "C" void* bir_objc_lookup_super2_imp(void* super_struct, const char* sel) {
    if (!super_struct || !sel) return nullptr;
    struct ObjcSuper2 { void* receiver; void* current_class; };
    auto* s = static_cast<ObjcSuper2*>(super_struct);
    bir::ObjcClass* cur = bir::objc_class_from_pointer(s->current_class);
    if (!cur) cur = static_cast<bir::ObjcClass*>(s->current_class);
    if (!cur || !cur->superclass) {
        if (strncmp(sel, "init", 4) == 0) {
            return reinterpret_cast<void*>(bir_objc_super_default_init);
        }
        return nullptr;
    }
    for (auto* c = cur->superclass; c; c = c->superclass) {
        for (const auto& m : c->instance_methods) if (m.sel == sel) return m.imp;
    }
    if (strncmp(sel, "init", 4) == 0) {
        return reinterpret_cast<void*>(bir_objc_super_default_init);
    }
    return nullptr;
}

static void* lookup_imp_impl(void* obj, const char* sel, void* ra = nullptr, void* arg2 = nullptr) {
    if (!obj || !sel) return nullptr;
    {
        const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
        if (bits < 0x10000u || (bits & 7u) != 0u) {
            bir_diag_log(BIR_DIAG_WARN, "objc", "lookup-badrecv obj=%p sel=%s ra=%p",
                         obj, sel, ra);
            return nullptr;
        }
    }
    const bool bad_arg2 = arg2 &&
        (((reinterpret_cast<uintptr_t>(arg2) & 7u) != 0u) ||
         !bir::bir_objc_is_tracked_guest_object(arg2));
    if (bad_arg2 && (strcmp(sel, "_insertSubnode:atSubnodeIndex:sublayerIndex:andRemoveSubnode:") == 0 ||
                     strcmp(sel, "_addSubnode:") == 0 ||
                     strcmp(sel, "addSubnode:") == 0)) {
        bir_diag_log(BIR_DIAG_WARN, "objc", "diag-sub sel=%s self=%p sub=%p ra=%p",
                     sel, obj, arg2, ra);
    }
    if (bir_is_block_ptr(obj)) {
        if (strcmp(sel, "copy") == 0 || strcmp(sel, "copyWithZone:") == 0) {
            return reinterpret_cast<void*>(bir_objc_block_copy_imp);
        }
        if (strcmp(sel, "retain") == 0 || strcmp(sel, "release") == 0 ||
            strcmp(sel, "autorelease") == 0) {
            return reinterpret_cast<void*>(bir_objc_block_identity_imp);
        }
        bir::log_objc_selector_miss("NSBlock", sel, obj);
        return nullptr;
    }
    const bool dbg_prox = (strcmp(sel, "setProximityChanged:") == 0);
    if (dbg_prox) {
        bir::ObjcClass* dbg_cls =
            bir::objc_class_from_pointer(static_cast<bir::ObjcObject*>(obj)->isa);
        bir_diag_log(BIR_DIAG_WARN, "objc", "lookup prox obj=%p isa=%p cls=%s",
                     obj, static_cast<bir::ObjcObject*>(obj)->isa,
                     dbg_cls ? dbg_cls->name.c_str() : "(null)");
    }
    auto raw_cls_it = bir::g_raw_class_map.find(obj);
    if (raw_cls_it != bir::g_raw_class_map.end()) {
        for (auto* c = raw_cls_it->second; c; c = c->superclass) {
            for (const auto& m : c->class_methods) if (m.sel == sel) return m.imp;
        }
        for (auto* c = raw_cls_it->second; c; c = c->superclass) {
            for (const auto& m : c->instance_methods) if (m.sel == sel) {
                if (dbg_prox) bir_diag_log(BIR_DIAG_WARN, "objc", "lookup prox raw hit imp=%p", m.imp);
                return m.imp;
            }
        }
        if (dbg_prox) bir_diag_log(BIR_DIAG_WARN, "objc", "lookup prox raw miss");
        bir::log_objc_selector_miss(raw_cls_it->second ? raw_cls_it->second->name.c_str() : "(raw)", sel, obj);
        return nullptr;
    }
    auto* hdr = static_cast<bir::ObjcObject*>(obj);
    if (hdr->isa == bir::g_meta_root) {
        for (auto* c = static_cast<bir::ObjcClass*>(obj); c; c = c->superclass) {
            for (const auto& m : c->class_methods) if (m.sel == sel) return m.imp;
        }
    }
    // 校验 isa 确实是已登记 ObjcClass，避免把非 ObjC 指针（Swift 值/随机缓冲）当对象解引用。
    bir::ObjcClass* isa_cls = bir::objc_class_from_pointer(hdr->isa);
    if (!isa_cls) {
        bir_diag_log(BIR_DIAG_WARN, "objc", "miss-ra cls=(unknown-isa) sel=%s obj=%p ra=%p",
                     sel, obj, ra);
        bir::log_objc_selector_miss("(unknown-isa)", sel, obj);
        return nullptr;
    }
    if (strcmp(sel, "view") == 0 && isa_cls && isa_cls->name.find("StatusBar") != std::string::npos) {
        std::string names;
        for (const auto& m : isa_cls->instance_methods) { names += m.sel; names += ","; }
        std::string snames;
        if (auto* sc = isa_cls->superclass) {
            for (const auto& m : sc->instance_methods) { snames += m.sel; snames += ","; }
        }
        const uint64_t* q = reinterpret_cast<const uint64_t*>(obj);
        bir_diag_log(BIR_DIAG_WARN, "objc", "StatusBar.view obj=%p q20=%llx q28=%llx q30=%llx q38=%llx q438=%llx q440=%llx q448=%llx",
                     obj, (unsigned long long)q[4], (unsigned long long)q[5],
                     (unsigned long long)q[6], (unsigned long long)q[7],
                     (unsigned long long)q[0x438/8], (unsigned long long)q[0x440/8],
                     (unsigned long long)q[0x448/8]);
        bir_diag_log(BIR_DIAG_WARN, "objc", "StatusBar.view miss obj=%p cls=%s super=%s nm=%zu methods=%s sm=%zu supermethods=%s",
                     obj, isa_cls->name.c_str(),
                     isa_cls->superclass ? isa_cls->superclass->name.c_str() : "(null)",
                     isa_cls->instance_methods.size(), names.substr(0, 200).c_str(),
                     isa_cls->superclass ? isa_cls->superclass->instance_methods.size() : 0u,
                     snames.substr(0, 500).c_str());
    }
    {
        int depth = 0;
        for (auto* c = isa_cls; c && depth < 256; c = c->superclass, ++depth) {
            for (const auto& m : c->instance_methods) if (m.sel == sel) {
                if (dbg_prox) bir_diag_log(BIR_DIAG_WARN, "objc", "lookup prox hit imp=%p", m.imp);
                return m.imp;
            }
        }
        if (depth >= 256) {
            bir_diag_log(BIR_DIAG_WARN, "objc", "lookup-supercycle cls=%s sel=%s obj=%p",
                         isa_cls ? isa_cls->name.c_str() : "?", sel, obj);
        }
    }
    if (dbg_prox) bir_diag_log(BIR_DIAG_WARN, "objc", "lookup prox miss cls=%s", isa_cls->name.c_str());
    bir::log_objc_selector_miss(isa_cls->name.c_str(), sel, obj);
    return nullptr;
}

extern "C" void* bir_objc_lookup_imp(void* obj, const char* sel) {
    return lookup_imp_impl(obj, sel, nullptr, nullptr);
}
extern "C" void* bir_objc_lookup_imp_ra(void* obj, const char* sel, void* ra, void* arg2) {
    return lookup_imp_impl(obj, sel, ra, arg2);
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


#if defined(__ANDROID__)
// 让本运行库内所有 C++ new/delete（内建 Foundation/UIKit 对象、ObjC 类对象、
// STL 容器）都使用 canonical 指针，避免 guest 的 bit63 清除逻辑破坏对象地址。
void* operator new(std::size_t sz) {
    void* p = bir_canon_alloc_impl(sz, alignof(std::max_align_t), false);
    if (!p) std::abort();
    return p;
}
void* operator new(std::size_t sz, const std::nothrow_t&) noexcept {
    return bir_canon_alloc_impl(sz, alignof(std::max_align_t), false);
}
void* operator new[](std::size_t sz) {
    void* p = bir_canon_alloc_impl(sz, alignof(std::max_align_t), false);
    if (!p) std::abort();
    return p;
}
void* operator new[](std::size_t sz, const std::nothrow_t&) noexcept {
    return bir_canon_alloc_impl(sz, alignof(std::max_align_t), false);
}
void* operator new(std::size_t sz, std::align_val_t al) {
    size_t a = static_cast<size_t>(al);
    if (a < 16u) a = 16u;
    void* p = bir_canon_alloc_impl(sz, a, false);
    if (!p) std::abort();
    return p;
}
void* operator new(std::size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
    size_t a = static_cast<size_t>(al);
    if (a < 16u) a = 16u;
    return bir_canon_alloc_impl(sz, a, false);
}
void* operator new[](std::size_t sz, std::align_val_t al) {
    size_t a = static_cast<size_t>(al);
    if (a < 16u) a = 16u;
    void* p = bir_canon_alloc_impl(sz, a, false);
    if (!p) std::abort();
    return p;
}
void* operator new[](std::size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
    size_t a = static_cast<size_t>(al);
    if (a < 16u) a = 16u;
    return bir_canon_alloc_impl(sz, a, false);
}
void operator delete(void* p) noexcept { bir_canon_free_impl(p); }
void operator delete(void* p, std::size_t) noexcept { bir_canon_free_impl(p); }
void operator delete[](void* p) noexcept { bir_canon_free_impl(p); }
void operator delete[](void* p, std::size_t) noexcept { bir_canon_free_impl(p); }
void operator delete(void* p, std::align_val_t) noexcept { bir_canon_free_impl(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { bir_canon_free_impl(p); }
void operator delete[](void* p, std::align_val_t) noexcept { bir_canon_free_impl(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { bir_canon_free_impl(p); }
#endif
