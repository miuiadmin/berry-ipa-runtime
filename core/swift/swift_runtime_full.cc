// 洁净室 Swift 5/6 ARM64 完整运行时 ABI 垫片（libswiftCore / libswift_Concurrency 商业应用全量符号）：
// 覆盖空集合单例锚点、_swift_FORCE_LOAD_$_* 链接锚点、Box/Error/Array 值见证、
// 计数缩放 ARC / Weak / Unowned、泛型/不透明/关联/函数/元组 Metadata、动态类型转换、
// 单/多负载 Enum 布局与标签编解码、KeyPath、Continuation/Coroutine/Task 并发运行时与 CSPRNG。
#include "bir/diag.h"
#include "bir/objc.h"

#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 第一部分：Swift 5/6 ARM64 核心对象布局与安全辅助原语
// ============================================================================

// 与 swift_runtime.cc / swift_stdlib_ext.cc / swift_collections_bridge.cc 严格一致的 16 字节头部
struct SwiftHeapObject {
    const void*          metadata;
    std::atomic<int64_t> refcount;
};

static_assert(sizeof(SwiftHeapObject) == 16u, "SwiftHeapObject must be 16 bytes");
static_assert(offsetof(SwiftHeapObject, metadata) == 0u, "metadata must be at offset 0");
static_assert(offsetof(SwiftHeapObject, refcount) == 8u, "refcount must be at offset 8");
static_assert(std::is_trivially_destructible_v<SwiftHeapObject>,
              "SwiftHeapObject must be trivially destructible for free()");

// 与 swift_runtime.cc 严格一致的 8 字节弱引用/无主引用槽
struct SwiftWeakReference {
    std::atomic<SwiftHeapObject*> ptr;
};

struct SwiftUnownedReference {
    std::atomic<void*> ptr;
};

static_assert(sizeof(SwiftWeakReference) == sizeof(void*),
              "SwiftWeakReference must be pointer-sized");
static_assert(sizeof(SwiftUnownedReference) == sizeof(void*),
              "SwiftUnownedReference must be pointer-sized");

// Swift 5/6 Metadata Kind 常量
constexpr uintptr_t kMetadataKindClass            = 0x000u;
constexpr uintptr_t kMetadataKindStruct           = 0x200u;
constexpr uintptr_t kMetadataKindEnum             = 0x201u;
constexpr uintptr_t kMetadataKindOpaque           = 0x300u;
constexpr uintptr_t kMetadataKindTuple            = 0x301u;
constexpr uintptr_t kMetadataKindFunction         = 0x302u;
constexpr uintptr_t kMetadataKindExistential      = 0x303u;
constexpr uintptr_t kMetadataKindMetatype         = 0x304u;
constexpr uintptr_t kMetadataKindObjCClassWrapper = 0x305u;
constexpr uintptr_t kMetadataKindHeapLocalVar     = 0x400u;

constexpr size_t kMetadataStateComplete = 0u;

// 永生对象引用计数哨兵：避免 swift_retain/swift_release 将静态单例或正在析构对象减至 0 触发 free()
constexpr int64_t kImmortalRefcount  = (1ll << 50);
constexpr int64_t kImmortalThreshold = (1ll << 48);

// Swift 5/6 BridgeObject 高位标记位
constexpr uint64_t kBridgeObjBitSmall    = 1ull << 61;
constexpr uint64_t kBridgeObjBitCocoa    = 1ull << 62;
constexpr uint64_t kBridgeObjBitImmortal = 1ull << 63;
constexpr uint64_t kBridgeObjPtrMask     = 0x0000FFFFFFFFFFFFull;

// DynamicCast 标志位（对齐 Swift Casting.h）
constexpr size_t kCastFlagUnconditional    = 0x1u;
constexpr size_t kCastFlagTakeOnSuccess    = 0x2u;
constexpr size_t kCastFlagDestroyOnFailure = 0x4u;

constexpr size_t   kSwiftDefaultAlign  = 16u;
constexpr size_t   kSwiftMaxAlign      = 1u << 16; // 64 KiB 对齐上限
constexpr size_t   kSwiftMaxAllocBytes = 1u << 28; // 256 MiB 安全上限
constexpr uint64_t kSwiftErrorMagic    = 0x4249524552524F52ull; // "BIRERROR"
constexpr uint64_t kSwiftKeyPathMagic  = 0x4249524B50415448ull; // "BIRKPATH"
constexpr uint64_t kSwiftBoxMetaMagic  = 0x424952424F584D54ull; // "BIRBOXMT"

struct SwiftMetadataResponse {
    const void* value;
    size_t      state;
};

static_assert(sizeof(SwiftMetadataResponse) == 2u * sizeof(void*),
              "SwiftMetadataResponse must return in (x0, x1)");

struct SwiftMetadataDependency {
    const void* metadata;
    size_t      requirement;
};

static_assert(sizeof(SwiftMetadataDependency) == 2u * sizeof(void*),
              "SwiftMetadataDependency must return in (x0, x1)");

struct SwiftBoxPair {
    SwiftHeapObject* object;
    void*            buffer;
};

static_assert(sizeof(SwiftBoxPair) == 2u * sizeof(void*),
              "SwiftBoxPair must return in (x0, x1)");

struct SwiftOffsetPair {
    size_t first;
    size_t second;
};

static_assert(sizeof(SwiftOffsetPair) == 2u * sizeof(size_t),
              "SwiftOffsetPair must return in (x0, x1)");

struct SwiftErrorValueResult {
    const void* value;
    const void* type;
    const void* error_conformance;
};

struct SwiftTypeLayout {
    size_t   size;
    size_t   stride;
    uint32_t flags; // 低 8 位为 alignmentMask
    uint32_t extra_inhabitant_count;
};

struct alignas(16) SwiftValueWitnessTable {
    void*    (*initialize_buffer_with_copy)(void*, void*, const void*);
    void     (*destroy)(void*, const void*);
    void*    (*initialize_with_copy)(void*, void*, const void*);
    void*    (*assign_with_copy)(void*, void*, const void*);
    void*    (*initialize_with_take)(void*, void*, const void*);
    void*    (*assign_with_take)(void*, void*, const void*);
    uint32_t (*get_enum_tag_single_payload)(const void*, uint32_t, const void*);
    void     (*store_enum_tag_single_payload)(void*, uint32_t, uint32_t, const void*);
    SwiftTypeLayout layout;
};

struct alignas(16) SwiftFullMetadata {
    const SwiftValueWitnessTable* value_witnesses; // 位于 address point 之前 -8 字节
    uintptr_t                     kind;            // Metadata* address point
    const void*                   descriptor;
    const void*                   generic_arg0;
    uint32_t                      flags;
    uint32_t                      reserved;
    // Swift ABI 扩展区：metadata 地址点 = 结构内 0x08，故 abi_extra[0] = metadata+0x20。
    // 泛型实参元数据在 metadata+0x50（abi_extra+0x30）；字段偏移向量位置由类描述符给出。
    uint8_t                       abi_extra[0x100];
    SwiftValueWitnessTable        owned_vwt;
};
static_assert(offsetof(SwiftFullMetadata, abi_extra) == 0x28u,
              "abi_extra must start at metadata + 0x20");

struct alignas(16) SwiftMetatypeMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;          // kMetadataKindMetatype
    const void*                   instance_type; // +8: Swift ABI MetatypeMetadata::InstanceType
    SwiftValueWitnessTable        owned_vwt;
};

struct alignas(16) SwiftFunctionMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind;        // kMetadataKindFunction
    size_t                        flags;       // +8: FunctionTypeFlags
    const void*                   result_type; // +16: ResultType
    const void*                   params[4];   // +24: 最多内联 4 个参数类型指针
    SwiftValueWitnessTable        owned_vwt;
};

struct alignas(16) SwiftBoxMetadataRecord {
    const SwiftValueWitnessTable* value_witnesses;
    uintptr_t                     kind; // kMetadataKindHeapLocalVar
    uint64_t                      magic;
    const void*                   element_type;
    size_t                        value_offset;
    size_t                        value_size;
    SwiftValueWitnessTable        owned_vwt;
};

struct alignas(16) SwiftErrorObject {
    SwiftHeapObject header;
    uint64_t        magic;
    const void*     type;
    const void*     error_conformance;
    size_t          value_offset;
    size_t          value_size;
    uint64_t        reserved;
};

static_assert(sizeof(SwiftErrorObject) % 16u == 0u,
              "SwiftErrorObject must preserve 16-byte alignment");

struct alignas(16) SwiftKeyPathObject {
    SwiftHeapObject header;
    uint64_t        magic;
    const void*     pattern;
    const void*     arguments;
    size_t          byte_offset;
    uint64_t        has_offset;
};

struct SwiftWitnessTableRecord {
    static constexpr size_t kSlotCount = 32u;
    const void* slots[kSlotCount]{};
};

struct SwiftEnumLayoutInfo {
    size_t   payload_size      = 0u;
    size_t   extra_tag_bytes   = 0u;
    uint32_t extra_inhabitants = 0u;
    uint32_t empty_cases       = 0u;
    uint32_t payload_cases     = 0u;
    size_t   total_size        = 0u;
    size_t   total_stride      = 1u;
    size_t   alignment         = 1u;
};

struct SwiftEmptyCollectionStorage {
    SwiftHeapObject header;
    uint64_t        zero_payload[16]; // 128 字节零初始化（count=0, capacity=0, scale=0 等）
};

static_assert(offsetof(SwiftEmptyCollectionStorage, header) == 0u,
              "Empty storage must start with SwiftHeapObject");

// ============================================================================
// 第二部分：静态单例、Force-Load 锚点与全局状态表
// ============================================================================

static uintptr_t g_swift_force_load_anchor        = 0u;
static uint64_t  g_swift_async_extended_fp_flags  = 0u;

alignas(16) static SwiftEmptyCollectionStorage g_empty_array_storage{};
alignas(16) static SwiftEmptyCollectionStorage g_empty_dictionary_singleton{};
alignas(16) static SwiftEmptyCollectionStorage g_empty_set_singleton{};

std::mutex                                          g_full_meta_mu;
std::unordered_set<const void*>                     g_managed_metadata;
std::unordered_map<const void*, const void*>        g_class_superclass;
std::unordered_map<const void*, SwiftFullMetadata*> g_singleton_metadata;
std::unordered_map<const void*, const void*>        g_metatype_metadata;
std::unordered_map<std::string, const void*>        g_opaque_metadata;
std::unordered_map<std::string, const void*>        g_opaque_conformances;
std::unordered_map<std::string, const void*>        g_assoc_type_cache;
std::unordered_map<std::string, const void*>        g_assoc_conf_cache;
std::unordered_map<std::string, const void*>        g_mangled_type_cache;
std::unordered_map<std::string, const void*>        g_func_meta_cache;
std::unordered_map<const void*, SwiftEnumLayoutInfo> g_enum_layouts;
std::unordered_map<const void*, SwiftBoxMetadataRecord*> g_box_meta_cache;
std::unordered_map<const void*, SwiftKeyPathObject*> g_keypath_cache;

std::mutex                                          g_arc_state_mu;
std::unordered_map<const void*, int64_t>            g_unowned_counts;
std::unordered_set<const void*>                     g_deallocating_objects;

struct SwiftContinuationState {
    void*  context   = nullptr;
    size_t flags     = 0u;
    bool   resumed   = false;
    bool   has_error = false;
    void*  error_obj = nullptr;
};

struct SwiftCancellationHandlerNode {
    SwiftCancellationHandlerNode* next = nullptr;
    void (*handler)(void*)             = nullptr;
    void* context                      = nullptr;
};

std::mutex                                           g_concurrency_mu;
std::unordered_map<void*, SwiftContinuationState>    g_continuations;
std::unordered_set<SwiftCancellationHandlerNode*>    g_live_cancel_handlers;
// 使用平凡指针 thread_local，避免 Android Bionic 下非平凡 TLS 析构依赖
thread_local SwiftCancellationHandlerNode*           g_tls_cancel_head = nullptr;
thread_local void*                                   g_tls_executor_id = nullptr;

// ============================================================================
// 第三部分：通用工具函数（指针合法性、对齐、Value Witness 读取）
// ============================================================================

inline bool is_valid_user_ptr(const void* p) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    return addr >= 0x10000u && (addr & (1ull << 63)) == 0u;
}

inline bool is_tagged_or_null(const void* p) {
    const uintptr_t bits = reinterpret_cast<uintptr_t>(p);
    return bits == 0u || (bits & (1ull << 63)) != 0u || (bits & 0x7u) != 0u;
}

inline bool is_static_singleton(const void* p) {
    return p == &g_empty_array_storage ||
           p == &g_empty_dictionary_singleton ||
           p == &g_empty_set_singleton;
}

inline size_t align_up(size_t value, size_t alignment) {
    if (alignment <= 1u) return value;
    return (value + alignment - 1u) & ~(alignment - 1u);
}

size_t sanitize_align_from_mask(size_t align_mask) {
    if (align_mask == 0u || align_mask == ~static_cast<size_t>(0)) {
        return kSwiftDefaultAlign;
    }
    if (align_mask >= kSwiftMaxAlign) {
        return kSwiftDefaultAlign;
    }
    const size_t desired = align_mask + 1u;
    size_t pow2 = sizeof(void*);
    while (pow2 < desired && pow2 < kSwiftMaxAlign) {
        pow2 <<= 1u;
    }
    return pow2;
}

size_t sanitize_element_align_from_flags(uint32_t flags) {
    const size_t raw = static_cast<size_t>(flags & 0xFFu) + 1u;
    if (raw == 0u || (raw & (raw - 1u)) != 0u || raw > 64u) {
        return alignof(void*);
    }
    return raw;
}

void append_raw_u64(std::string& out, uint64_t v) {
    out.append(reinterpret_cast<const char*>(&v), sizeof(v));
}

const SwiftValueWitnessTable* try_get_vwt(const void* meta) {
    if (!is_valid_user_ptr(meta)) return nullptr;
    const auto* vwt = reinterpret_cast<const SwiftValueWitnessTable* const*>(meta)[-1];
    if (!is_valid_user_ptr(vwt)) return nullptr;
    if (vwt->layout.size > kSwiftMaxAllocBytes || vwt->layout.stride > kSwiftMaxAllocBytes) {
        return nullptr;
    }
    return vwt;
}

void read_type_layout_from_metadata(const void* meta,
                                    size_t& out_size,
                                    size_t& out_stride,
                                    size_t& out_align,
                                    uint32_t& out_xi) {
    out_size   = sizeof(void*);
    out_stride = sizeof(void*);
    out_align  = alignof(void*);
    out_xi     = 0u;
    const SwiftValueWitnessTable* vwt = try_get_vwt(meta);
    if (!vwt) return;
    out_size   = vwt->layout.size;
    out_stride = (vwt->layout.stride == 0u && vwt->layout.size > 0u)
                     ? vwt->layout.size
                     : vwt->layout.stride;
    out_align  = sanitize_element_align_from_flags(vwt->layout.flags);
    out_xi     = vwt->layout.extra_inhabitant_count;
}

void read_type_layout_ptr(const void* layout_ptr,
                          size_t& out_size,
                          size_t& out_stride,
                          size_t& out_align,
                          uint32_t& out_xi,
                          uint32_t& out_flags) {
    out_size   = sizeof(void*);
    out_stride = sizeof(void*);
    out_align  = alignof(void*);
    out_xi     = 0u;
    out_flags  = static_cast<uint32_t>(alignof(void*) - 1u);
    if (!is_valid_user_ptr(layout_ptr)) return;

    const auto* tl = static_cast<const SwiftTypeLayout*>(layout_ptr);
    if (tl->size <= kSwiftMaxAllocBytes) {
        out_size = tl->size;
    }
    if (tl->stride <= kSwiftMaxAllocBytes) {
        out_stride = (tl->stride == 0u && out_size > 0u) ? out_size : tl->stride;
    } else {
        out_stride = out_size;
    }
    out_align = sanitize_element_align_from_flags(tl->flags);
    out_xi    = tl->extra_inhabitant_count;
    out_flags = tl->flags;
}

// 默认 Value Witness Table 回调
size_t vwt_size_of(const void* meta) {
    const SwiftValueWitnessTable* vwt = try_get_vwt(meta);
    return vwt ? vwt->layout.size : sizeof(void*);
}

void vwt_noop_destroy(void*, const void*) {}

void* vwt_copy_init(void* dest, void* src, const void* meta) {
    const size_t sz = vwt_size_of(meta);
    if (dest && src && sz > 0u) memcpy(dest, src, sz);
    return dest;
}

void* vwt_copy_assign(void* dest, void* src, const void* meta) {
    const size_t sz = vwt_size_of(meta);
    if (dest && src && sz > 0u) memmove(dest, src, sz);
    return dest;
}

uint32_t vwt_get_tag_sp(const void*, uint32_t, const void*) { return 0u; }
void     vwt_store_tag_sp(void*, uint32_t, uint32_t, const void*) {}

void init_default_vwt(SwiftValueWitnessTable& vwt,
                      size_t size,
                      size_t stride,
                      uint32_t align_mask,
                      uint32_t extra_inhabitants = 0u) {
    vwt.initialize_buffer_with_copy   = vwt_copy_init;
    vwt.destroy                       = vwt_noop_destroy;
    vwt.initialize_with_copy          = vwt_copy_init;
    vwt.assign_with_copy              = vwt_copy_assign;
    vwt.initialize_with_take          = vwt_copy_init;
    vwt.assign_with_take              = vwt_copy_assign;
    vwt.get_enum_tag_single_payload   = vwt_get_tag_sp;
    vwt.store_enum_tag_single_payload = vwt_store_tag_sp;
    vwt.layout.size                   = size;
    vwt.layout.stride                 = stride;
    vwt.layout.flags                  = align_mask & 0xFFu;
    vwt.layout.extra_inhabitant_count = extra_inhabitants;
}

SwiftFullMetadata* alloc_managed_full_metadata(uintptr_t kind,
                                               const void* descriptor,
                                               const void* arg0,
                                               size_t size,
                                               size_t stride,
                                               uint32_t align_mask,
                                               size_t extra_tail_bytes = 0u) {
    const size_t safe_tail = (extra_tail_bytes <= (1u << 20)) ? extra_tail_bytes : 0u;
    const size_t total     = align_up(sizeof(SwiftFullMetadata) + safe_tail, kSwiftDefaultAlign);
    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, total) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, total);
    auto* full = static_cast<SwiftFullMetadata*>(mem);
    init_default_vwt(full->owned_vwt, size, stride, align_mask);
    full->value_witnesses = &full->owned_vwt;
    full->kind            = kind;
    full->descriptor      = descriptor;
    full->generic_arg0    = arg0;
    *reinterpret_cast<const void**>(full->abi_extra + 0x30u) = arg0;
    return full;
}

// 静态内置 Metadata 与单例初始化
const void* builtin_singleton_metadata(size_t slot_index) {
    static SwiftFullMetadata s_metas[4]{};
    static std::once_flag    s_once;
    std::call_once(s_once, []() {
        for (size_t i = 0u; i < 4u; ++i) {
            init_default_vwt(s_metas[i].owned_vwt,
                             sizeof(void*),
                             sizeof(void*),
                             static_cast<uint32_t>(alignof(void*) - 1u));
            s_metas[i].value_witnesses = &s_metas[i].owned_vwt;
            s_metas[i].kind            = kMetadataKindClass;
        }
    });
    return &s_metas[slot_index & 3u].kind;
}

void ensure_empty_singletons_initialized() {
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        g_empty_array_storage.header.metadata = builtin_singleton_metadata(0u);
        g_empty_array_storage.header.refcount.store(kImmortalRefcount, std::memory_order_release);
        memset(g_empty_array_storage.zero_payload, 0, sizeof(g_empty_array_storage.zero_payload));

        g_empty_dictionary_singleton.header.metadata = builtin_singleton_metadata(1u);
        g_empty_dictionary_singleton.header.refcount.store(kImmortalRefcount, std::memory_order_release);
        memset(g_empty_dictionary_singleton.zero_payload, 0, sizeof(g_empty_dictionary_singleton.zero_payload));

        g_empty_set_singleton.header.metadata = builtin_singleton_metadata(2u);
        g_empty_set_singleton.header.refcount.store(kImmortalRefcount, std::memory_order_release);
        memset(g_empty_set_singleton.zero_payload, 0, sizeof(g_empty_set_singleton.zero_payload));
    });
}

void* empty_array_storage_addr() {
    ensure_empty_singletons_initialized();
    return &g_empty_array_storage;
}

void* empty_dictionary_storage_addr() {
    ensure_empty_singletons_initialized();
    return &g_empty_dictionary_singleton;
}

// ============================================================================
// 第四部分：内部 ARC 帮助函数（兼容 SwiftHeapObject 与 ObjC 桥接对象）
// ============================================================================

bool is_object_deallocating(const void* obj) {
    if (!obj) return true;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    return g_deallocating_objects.count(obj) != 0u;
}

void release_heap_object_n(SwiftHeapObject* obj, int64_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    const int64_t cur = obj->refcount.load(std::memory_order_acquire);
    if (cur >= kImmortalThreshold) return;
    const int64_t prev = obj->refcount.fetch_sub(n, std::memory_order_acq_rel);
    if (prev <= n) {
        {
            std::lock_guard<std::mutex> lk(g_arc_state_mu);
            g_deallocating_objects.erase(obj);
            g_unowned_counts.erase(obj);
        }
        free(obj);
    }
}

void retain_heap_object_n(SwiftHeapObject* obj, int64_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    const int64_t cur = obj->refcount.load(std::memory_order_acquire);
    if (cur >= kImmortalThreshold) return;
    obj->refcount.fetch_add(n, std::memory_order_relaxed);
}

void retain_objc_object_n(void* obj, int64_t n) {
    if (!obj || n <= 0) return;
    auto fn = reinterpret_cast<void* (*)(void*)>(bir_resolve_objc_symbol("objc_retain"));
    if (!fn) return;
    for (int64_t i = 0; i < n; ++i) fn(obj);
}

void release_objc_object_n(void* obj, int64_t n) {
    if (!obj || n <= 0) return;
    auto fn = reinterpret_cast<void (*)(void*)>(bir_resolve_objc_symbol("objc_release"));
    if (!fn) return;
    for (int64_t i = 0; i < n; ++i) fn(obj);
}

// 区分 SwiftHeapObject 与 ObjC 堆对象（objc_runtime.cc 注册类 hdr.refcount == 1000000）
bool looks_like_objc_class(const void* cls_ptr) {
    if (!is_valid_user_ptr(cls_ptr)) return false;
    {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        if (g_managed_metadata.count(cls_ptr) != 0u) return false;
    }
    const auto* obj = static_cast<const ObjcObject*>(cls_ptr);
    return is_valid_user_ptr(obj->isa) && obj->refcount == 1000000;
}

bool looks_like_objc_instance(const void* obj_ptr) {
    if (!is_valid_user_ptr(obj_ptr)) return false;
    const auto* hdr = static_cast<const ObjcObject*>(obj_ptr);
    return looks_like_objc_class(hdr->isa);
}

// ============================================================================
// 第五部分：Heap / Box / Error / Array Value Witness 实现
// ============================================================================

const SwiftBoxMetadataRecord* get_or_create_box_metadata(const void* elem_type,
                                                         size_t value_offset,
                                                         size_t value_size) {
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_box_meta_cache.find(elem_type);
    if (it != g_box_meta_cache.end()) {
        return it->second;
    }
    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, sizeof(SwiftBoxMetadataRecord)) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftBoxMetadataRecord));
    auto* rec = static_cast<SwiftBoxMetadataRecord*>(mem);
    init_default_vwt(rec->owned_vwt,
                     sizeof(void*),
                     sizeof(void*),
                     static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind            = kMetadataKindHeapLocalVar;
    rec->magic           = kSwiftBoxMetaMagic;
    rec->element_type    = elem_type;
    rec->value_offset    = value_offset;
    rec->value_size      = value_size;
    g_managed_metadata.insert(&rec->kind);
    g_box_meta_cache[elem_type] = rec;
    return rec;
}

SwiftBoxPair alloc_box_internal(const void* type, size_t align_mask_hint) {
    size_t   val_size   = 64u;
    size_t   val_stride = 64u;
    size_t   val_align  = kSwiftDefaultAlign;
    uint32_t val_xi     = 0u;
    if (type) {
        read_type_layout_from_metadata(type, val_size, val_stride, val_align, val_xi);
        if (val_size == 0u) val_size = 1u;
    }
    if (align_mask_hint != 0u && align_mask_hint < kSwiftMaxAlign) {
        const size_t hint_align = sanitize_align_from_mask(align_mask_hint);
        if (hint_align > val_align) val_align = hint_align;
    }
    if (val_align < alignof(void*)) val_align = alignof(void*);

    const size_t val_offset  = align_up(sizeof(SwiftHeapObject), val_align);
    const size_t alloc_align = (val_align < kSwiftDefaultAlign) ? kSwiftDefaultAlign : val_align;
    const size_t total_size  = align_up(val_offset + val_size, alloc_align);

    void* mem = nullptr;
    if (posix_memalign(&mem, alloc_align, total_size) != 0 || !mem) {
        return {nullptr, nullptr};
    }
    memset(mem, 0, total_size);

    const SwiftBoxMetadataRecord* box_meta =
        get_or_create_box_metadata(type, val_offset, val_size);
    auto* obj = static_cast<SwiftHeapObject*>(mem);
    obj->metadata = box_meta ? static_cast<const void*>(&box_meta->kind)
                             : builtin_singleton_metadata(3u);
    obj->refcount.store(1, std::memory_order_relaxed);
    void* buf = static_cast<uint8_t*>(mem) + val_offset;
    return {obj, buf};
}

SwiftBoxPair rt_swift_allocBox(const void* type) {
    return alloc_box_internal(type, 0u);
}

void* rt_swift_projectBox(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj)) return nullptr;
    size_t val_offset = sizeof(SwiftHeapObject);
    if (is_valid_user_ptr(obj->metadata)) {
        const auto* rec = reinterpret_cast<const SwiftBoxMetadataRecord*>(
            static_cast<const uint8_t*>(obj->metadata) -
            offsetof(SwiftBoxMetadataRecord, kind));
        bool managed = false;
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            managed = (g_managed_metadata.count(obj->metadata) != 0u);
        }
        if (managed && rec->magic == kSwiftBoxMetaMagic && rec->value_offset >= sizeof(SwiftHeapObject)) {
            val_offset = rec->value_offset;
        }
    }
    return reinterpret_cast<uint8_t*>(obj) + val_offset;
}

void rt_swift_deallocBox(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    {
        std::lock_guard<std::mutex> lk(g_arc_state_mu);
        g_deallocating_objects.erase(obj);
        g_unowned_counts.erase(obj);
    }
    free(obj);
}

SwiftBoxPair rt_swift_makeBoxUnique(void* buffer, const void* type, size_t align_mask) {
    if (!buffer) {
        return alloc_box_internal(type, align_mask);
    }
    auto** box_slot = reinterpret_cast<SwiftHeapObject**>(buffer);
    SwiftHeapObject* old_box = *box_slot;
    if (!old_box || is_tagged_or_null(old_box)) {
        SwiftBoxPair fresh = alloc_box_internal(type, align_mask);
        *box_slot = fresh.object;
        return fresh;
    }

    size_t   val_size   = sizeof(void*);
    size_t   val_stride = sizeof(void*);
    size_t   val_align  = alignof(void*);
    uint32_t val_xi     = 0u;
    if (type) {
        read_type_layout_from_metadata(type, val_size, val_stride, val_align, val_xi);
    }
    if (align_mask != 0u && align_mask < kSwiftMaxAlign) {
        const size_t hint_align = sanitize_align_from_mask(align_mask);
        if (hint_align > val_align) val_align = hint_align;
    }
    const size_t val_offset = align_up(sizeof(SwiftHeapObject), val_align);
    void* old_buf = reinterpret_cast<uint8_t*>(old_box) + val_offset;

    if (!is_static_singleton(old_box) &&
        old_box->refcount.load(std::memory_order_acquire) == 1) {
        return {old_box, old_buf};
    }

    SwiftBoxPair fresh = alloc_box_internal(type, align_mask);
    if (!fresh.object || !fresh.buffer) {
        return {old_box, old_buf};
    }

    const SwiftValueWitnessTable* vwt = try_get_vwt(type);
    if (vwt && vwt->initialize_with_copy) {
        vwt->initialize_with_copy(fresh.buffer, old_buf, type);
    } else if (val_size > 0u) {
        memcpy(fresh.buffer, old_buf, val_size);
    }

    release_heap_object_n(old_box, 1);
    *box_slot = fresh.object;
    return fresh;
}

SwiftBoxPair rt_swift_allocError(const void* type,
                                 const void* error_conformance,
                                 void* initial_value,
                                 bool is_take) {
    size_t   val_size   = 32u;
    size_t   val_stride = 32u;
    size_t   val_align  = kSwiftDefaultAlign;
    uint32_t val_xi     = 0u;
    if (type) {
        read_type_layout_from_metadata(type, val_size, val_stride, val_align, val_xi);
        if (val_size == 0u) val_size = 1u;
    }
    const size_t val_offset  = align_up(sizeof(SwiftErrorObject), val_align);
    const size_t alloc_align = (val_align < kSwiftDefaultAlign) ? kSwiftDefaultAlign : val_align;
    const size_t total_size  = align_up(val_offset + val_size, alloc_align);

    void* mem = nullptr;
    if (posix_memalign(&mem, alloc_align, total_size) != 0 || !mem) {
        return {nullptr, nullptr};
    }
    memset(mem, 0, total_size);

    auto* err = static_cast<SwiftErrorObject*>(mem);
    err->header.metadata = builtin_singleton_metadata(3u);
    err->header.refcount.store(1, std::memory_order_relaxed);
    err->magic             = kSwiftErrorMagic;
    err->type              = type;
    err->error_conformance = error_conformance;
    err->value_offset      = val_offset;
    err->value_size        = val_size;

    void* val_buf = static_cast<uint8_t*>(mem) + val_offset;
    if (initial_value) {
        const SwiftValueWitnessTable* vwt = try_get_vwt(type);
        if (is_take && vwt && vwt->initialize_with_take) {
            vwt->initialize_with_take(val_buf, initial_value, type);
        } else if (!is_take && vwt && vwt->initialize_with_copy) {
            vwt->initialize_with_copy(val_buf, initial_value, type);
        } else {
            memcpy(val_buf, initial_value, val_size);
        }
    }
    return {&err->header, val_buf};
}

void rt_swift_getErrorValue(const SwiftHeapObject* error_object,
                            void** scratch,
                            SwiftErrorValueResult* out) {
    if (!out) return;
    out->value             = nullptr;
    out->type              = nullptr;
    out->error_conformance = nullptr;
    if (!error_object || is_tagged_or_null(error_object)) return;

    const auto* err = reinterpret_cast<const SwiftErrorObject*>(error_object);
    if (err->magic == kSwiftErrorMagic && err->value_offset >= sizeof(SwiftErrorObject)) {
        out->value             = reinterpret_cast<const uint8_t*>(err) + err->value_offset;
        out->type              = err->type;
        out->error_conformance = err->error_conformance;
        return;
    }

    // 兼容桥接 NSError* 等外部 Error 对象
    if (scratch) {
        *scratch   = const_cast<SwiftHeapObject*>(error_object);
        out->value = scratch;
    } else {
        out->value = error_object;
    }
    out->type              = error_object->metadata;
    out->error_conformance = nullptr;
}

void rt_swift_willThrowTypedImpl(void*, const void*, const void*) {}

void rt_swift_unexpectedError(void* error,
                              const char* filename_start,
                              intptr_t filename_length,
                              bool,
                              uintptr_t line) {
    if (filename_start && filename_length > 0 && filename_length < 4096) {
        fprintf(stderr,
                "[bir/swift] swift_unexpectedError at %.*s:%lu (error=%p)\n",
                static_cast<int>(filename_length),
                filename_start,
                static_cast<unsigned long>(line),
                error);
    } else {
        fprintf(stderr,
                "[bir/swift] swift_unexpectedError at line %lu (error=%p)\n",
                static_cast<unsigned long>(line),
                error);
    }
    if (error && !is_tagged_or_null(error)) {
        release_heap_object_n(static_cast<SwiftHeapObject*>(error), 1);
    }
}

void rt_swift_errorInMain(void* error) {
    fprintf(stderr, "[bir/swift] swift_errorInMain (error=%p)\n", error);
    if (error && !is_tagged_or_null(error)) {
        release_heap_object_n(static_cast<SwiftHeapObject*>(error), 1);
    }
}

void rt_swift_deletedMethodError() {
    fprintf(stderr, "[bir/swift] swift_deletedMethodError invoked\n");
}

SwiftHeapObject* rt_swift_initStackObject(const void* metadata, SwiftHeapObject* object) {
    if (!object) return nullptr;
    object->metadata = metadata;
    object->refcount.store(1, std::memory_order_relaxed);
    return object;
}

SwiftHeapObject* rt_swift_initStaticObject(const void* metadata, SwiftHeapObject* object) {
    if (!object) return nullptr;
    object->metadata = metadata;
    object->refcount.store(kImmortalRefcount, std::memory_order_release);
    return object;
}

void rt_swift_setDeallocating(SwiftHeapObject* object) {
    if (!object || is_tagged_or_null(object) || is_static_singleton(object)) return;
    {
        std::lock_guard<std::mutex> lk(g_arc_state_mu);
        g_deallocating_objects.insert(object);
    }
    // 将引用计数提升为永生哨兵，防止 deinit 期间偶发 retain/release 重入 free()
    object->refcount.store(kImmortalRefcount, std::memory_order_release);
}

void rt_swift_deallocPartialClassInstance(SwiftHeapObject* object,
                                          const void*,
                                          size_t,
                                          size_t) {
    if (!object || is_tagged_or_null(object) || is_static_singleton(object)) return;
    {
        std::lock_guard<std::mutex> lk(g_arc_state_mu);
        g_deallocating_objects.erase(object);
        g_unowned_counts.erase(object);
    }
    free(object);
}

void rt_swift_arrayDestroy(void* begin, size_t count, const void* self) {
    if (!begin || count == 0u || !self) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    if (!vwt || !vwt->destroy || vwt->destroy == vwt_noop_destroy) return;
    const size_t stride = (vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride;
    auto* base = static_cast<uint8_t*>(begin);
    for (size_t i = 0u; i < count; ++i) {
        vwt->destroy(base + i * stride, self);
    }
}

void rt_swift_arrayInitWithCopy(void* dest, void* src, size_t count, const void* self) {
    if (!dest || !src || count == 0u) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    const size_t stride =
        vwt ? ((vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride)
            : sizeof(void*);
    if (vwt && vwt->initialize_with_copy && vwt->initialize_with_copy != vwt_copy_init) {
        auto* d = static_cast<uint8_t*>(dest);
        auto* s = static_cast<uint8_t*>(src);
        for (size_t i = 0u; i < count; ++i) {
            vwt->initialize_with_copy(d + i * stride, s + i * stride, self);
        }
        return;
    }
    if (stride > 0u) {
        memcpy(dest, src, count * stride);
    }
}

void rt_swift_arrayInitWithTakeFrontToBack(void* dest, void* src, size_t count, const void* self) {
    if (!dest || !src || dest == src || count == 0u) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    const size_t stride =
        vwt ? ((vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride)
            : sizeof(void*);
    if (vwt && vwt->initialize_with_take && vwt->initialize_with_take != vwt_copy_init) {
        auto* d = static_cast<uint8_t*>(dest);
        auto* s = static_cast<uint8_t*>(src);
        for (size_t i = 0u; i < count; ++i) {
            vwt->initialize_with_take(d + i * stride, s + i * stride, self);
        }
        return;
    }
    if (stride > 0u) {
        memmove(dest, src, count * stride);
    }
}

void rt_swift_arrayInitWithTakeBackToFront(void* dest, void* src, size_t count, const void* self) {
    if (!dest || !src || dest == src || count == 0u) return;
    const SwiftValueWitnessTable* vwt = try_get_vwt(self);
    const size_t stride =
        vwt ? ((vwt->layout.stride == 0u) ? vwt->layout.size : vwt->layout.stride)
            : sizeof(void*);
    if (vwt && vwt->initialize_with_take && vwt->initialize_with_take != vwt_copy_init) {
        auto* d = static_cast<uint8_t*>(dest);
        auto* s = static_cast<uint8_t*>(src);
        for (size_t i = count; i > 0u; --i) {
            const size_t idx = i - 1u;
            vwt->initialize_with_take(d + idx * stride, s + idx * stride, self);
        }
        return;
    }
    if (stride > 0u) {
        memmove(dest, src, count * stride);
    }
}

// ============================================================================
// 第六部分：ARC 计数缩放 / Unowned / Weak / UnknownObject 引用操作
// ============================================================================

void* rt_swift_bridgeObjectRetain_n(void* obj, int32_t n) {
    if (!obj || n <= 0) return obj;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if ((bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall)) != 0u || (bits & 0x7u) != 0u) {
        return obj;
    }
    if ((bits & kBridgeObjBitCocoa) != 0u) {
        void* raw = reinterpret_cast<void*>(bits & kBridgeObjPtrMask);
        if (is_valid_user_ptr(raw)) {
            retain_objc_object_n(raw, n);
        }
        return obj;
    }
    retain_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
    return obj;
}

void rt_swift_bridgeObjectRelease_n(void* obj, int32_t n) {
    if (!obj || n <= 0) return;
    const uintptr_t bits = reinterpret_cast<uintptr_t>(obj);
    if ((bits & (kBridgeObjBitImmortal | kBridgeObjBitSmall)) != 0u || (bits & 0x7u) != 0u) {
        return;
    }
    if ((bits & kBridgeObjBitCocoa) != 0u) {
        void* raw = reinterpret_cast<void*>(bits & kBridgeObjPtrMask);
        if (is_valid_user_ptr(raw)) {
            release_objc_object_n(raw, n);
        }
        return;
    }
    release_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
}

void* rt_swift_unknownObjectRetain_n(void* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj)) return obj;
    if (looks_like_objc_instance(obj)) {
        retain_objc_object_n(obj, n);
        return obj;
    }
    retain_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
    return obj;
}

void rt_swift_unknownObjectRelease_n(void* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj)) return;
    if (looks_like_objc_instance(obj)) {
        release_objc_object_n(obj, n);
        return;
    }
    release_heap_object_n(static_cast<SwiftHeapObject*>(obj), n);
}

SwiftHeapObject* rt_swift_unownedRetain(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj) || is_static_singleton(obj)) return obj;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    g_unowned_counts[obj] += 1;
    return obj;
}

SwiftHeapObject* rt_swift_unownedRetain_n(SwiftHeapObject* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return obj;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    g_unowned_counts[obj] += n;
    return obj;
}

void rt_swift_unownedRelease(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    auto it = g_unowned_counts.find(obj);
    if (it != g_unowned_counts.end()) {
        if (--(it->second) <= 0) {
            g_unowned_counts.erase(it);
        }
    }
}

void rt_swift_unownedRelease_n(SwiftHeapObject* obj, int32_t n) {
    if (!obj || n <= 0 || is_tagged_or_null(obj) || is_static_singleton(obj)) return;
    std::lock_guard<std::mutex> lk(g_arc_state_mu);
    auto it = g_unowned_counts.find(obj);
    if (it != g_unowned_counts.end()) {
        it->second -= n;
        if (it->second <= 0) {
            g_unowned_counts.erase(it);
        }
    }
}

SwiftHeapObject* rt_swift_unownedRetainStrong(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj)) return obj;
    if (is_object_deallocating(obj)) return nullptr;
    retain_heap_object_n(obj, 1);
    return obj;
}

void rt_swift_unownedRetainStrongAndRelease(SwiftHeapObject* obj) {
    if (!obj || is_tagged_or_null(obj)) return;
    if (!is_object_deallocating(obj)) {
        retain_heap_object_n(obj, 1);
    }
    rt_swift_unownedRelease(obj);
}

SwiftWeakReference* rt_swift_weakAssign(SwiftWeakReference* ref, SwiftHeapObject* val) {
    if (ref) ref->ptr.store(val, std::memory_order_release);
    return ref;
}

SwiftWeakReference* rt_swift_weakCopyInit(SwiftWeakReference* dest, SwiftWeakReference* src) {
    SwiftHeapObject* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftWeakReference* rt_swift_weakCopyAssign(SwiftWeakReference* dest, SwiftWeakReference* src) {
    if (dest == src) return dest;
    SwiftHeapObject* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftWeakReference* rt_swift_weakTakeInit(SwiftWeakReference* dest, SwiftWeakReference* src) {
    SwiftHeapObject* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftWeakReference* rt_swift_weakTakeAssign(SwiftWeakReference* dest, SwiftWeakReference* src) {
    if (dest == src) return dest;
    SwiftHeapObject* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedInit(SwiftUnownedReference* ref, void* val) {
    if (ref) ref->ptr.store(val, std::memory_order_release);
    if (val && !is_tagged_or_null(val) && !looks_like_objc_instance(val)) {
        rt_swift_unownedRetain(static_cast<SwiftHeapObject*>(val));
    }
    return ref;
}

void rt_swift_unknownObjectUnownedDestroy(SwiftUnownedReference* ref) {
    if (!ref) return;
    void* old = ref->ptr.exchange(nullptr, std::memory_order_acq_rel);
    if (old && !is_tagged_or_null(old) && !looks_like_objc_instance(old)) {
        rt_swift_unownedRelease(static_cast<SwiftHeapObject*>(old));
    }
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedAssign(SwiftUnownedReference* ref, void* val) {
    if (!ref) return nullptr;
    void* old = ref->ptr.exchange(val, std::memory_order_acq_rel);
    if (val && !is_tagged_or_null(val) && !looks_like_objc_instance(val)) {
        rt_swift_unownedRetain(static_cast<SwiftHeapObject*>(val));
    }
    if (old && !is_tagged_or_null(old) && !looks_like_objc_instance(old)) {
        rt_swift_unownedRelease(static_cast<SwiftHeapObject*>(old));
    }
    return ref;
}

void* rt_swift_unknownObjectUnownedLoadStrong(SwiftUnownedReference* ref) {
    if (!ref) return nullptr;
    void* p = ref->ptr.load(std::memory_order_acquire);
    if (!p) return nullptr;
    if (!is_tagged_or_null(p) && is_object_deallocating(p)) return nullptr;
    return rt_swift_unknownObjectRetain_n(p, 1);
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedCopyInit(SwiftUnownedReference* dest,
                                                             SwiftUnownedReference* src) {
    void* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    return rt_swift_unknownObjectUnownedInit(dest, v);
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedCopyAssign(SwiftUnownedReference* dest,
                                                               SwiftUnownedReference* src) {
    if (dest == src) return dest;
    void* v = src ? src->ptr.load(std::memory_order_acquire) : nullptr;
    return rt_swift_unknownObjectUnownedAssign(dest, v);
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedTakeInit(SwiftUnownedReference* dest,
                                                             SwiftUnownedReference* src) {
    void* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) dest->ptr.store(v, std::memory_order_release);
    return dest;
}

SwiftUnownedReference* rt_swift_unknownObjectUnownedTakeAssign(SwiftUnownedReference* dest,
                                                               SwiftUnownedReference* src) {
    if (dest == src) return dest;
    void* v = src ? src->ptr.exchange(nullptr, std::memory_order_acq_rel) : nullptr;
    if (dest) {
        void* old = dest->ptr.exchange(v, std::memory_order_acq_rel);
        if (old && !is_tagged_or_null(old) && !looks_like_objc_instance(old)) {
            rt_swift_unownedRelease(static_cast<SwiftHeapObject*>(old));
        }
    }
    return dest;
}

SwiftWeakReference* rt_swift_unknownObjectWeakInit(SwiftWeakReference* ref, void* val) {
    if (ref) ref->ptr.store(static_cast<SwiftHeapObject*>(val), std::memory_order_release);
    return ref;
}

void rt_swift_unknownObjectWeakDestroy(SwiftWeakReference* ref) {
    if (ref) ref->ptr.store(nullptr, std::memory_order_release);
}

SwiftWeakReference* rt_swift_unknownObjectWeakAssign(SwiftWeakReference* ref, void* val) {
    if (ref) ref->ptr.store(static_cast<SwiftHeapObject*>(val), std::memory_order_release);
    return ref;
}

void* rt_swift_unknownObjectWeakLoadStrong(SwiftWeakReference* ref) {
    if (!ref) return nullptr;
    void* p = ref->ptr.load(std::memory_order_acquire);
    if (!p) return nullptr;
    if (!is_tagged_or_null(p) && is_object_deallocating(p)) return nullptr;
    return rt_swift_unknownObjectRetain_n(p, 1);
}

SwiftWeakReference* rt_swift_unknownObjectWeakCopyInit(SwiftWeakReference* dest,
                                                       SwiftWeakReference* src) {
    return rt_swift_weakCopyInit(dest, src);
}

SwiftWeakReference* rt_swift_unknownObjectWeakCopyAssign(SwiftWeakReference* dest,
                                                         SwiftWeakReference* src) {
    return rt_swift_weakCopyAssign(dest, src);
}

SwiftWeakReference* rt_swift_unknownObjectWeakTakeInit(SwiftWeakReference* dest,
                                                       SwiftWeakReference* src) {
    return rt_swift_weakTakeInit(dest, src);
}

SwiftWeakReference* rt_swift_unknownObjectWeakTakeAssign(SwiftWeakReference* dest,
                                                         SwiftWeakReference* src) {
    return rt_swift_weakTakeAssign(dest, src);
}

// ============================================================================
// 第七部分：Metadata 分配、泛型/单例/不透明/关联/函数/元组与动态替换
// ============================================================================

void* rt_swift_allocateGenericClassMetadata(const void* description,
                                            const void* const* arguments,
                                            const void*) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    // 额外尾分配 512 字节用于通用类字段偏移表、vtable 槽与泛型参数
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindClass,
        description,
        arg0,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        512u);
    if (!full) return nullptr;
    const void* addr_point = &full->kind;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_managed_metadata.insert(addr_point);
    return const_cast<void*>(addr_point);
}

void* rt_swift_allocateGenericValueMetadata(const void* description,
                                            const void* const* arguments,
                                            const void*,
                                            size_t extra_data_size) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    const size_t tail = (extra_data_size < 128u) ? 128u : extra_data_size;
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindStruct,
        description,
        arg0,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        tail);
    if (!full) return nullptr;
    const void* addr_point = &full->kind;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_managed_metadata.insert(addr_point);
    return const_cast<void*>(addr_point);
}

SwiftMetadataDependency rt_swift_updateClassMetadata2(void* self,
                                                      size_t,
                                                      size_t num_fields,
                                                      const void* const* field_types,
                                                      size_t* field_offsets) {
    size_t offset    = sizeof(SwiftHeapObject);
    size_t max_align = alignof(void*);
    for (size_t i = 0u; i < num_fields; ++i) {
        size_t   f_size   = sizeof(void*);
        size_t   f_stride = sizeof(void*);
        size_t   f_align  = alignof(void*);
        uint32_t f_xi     = 0u;
        uint32_t f_flags  = 0u;
        read_type_layout_ptr(
            field_types ? field_types[i] : nullptr, f_size, f_stride, f_align, f_xi, f_flags);
        offset = align_up(offset, f_align);
        if (field_offsets) {
            field_offsets[i] = offset;
        }
        offset += f_size;
        if (f_align > max_align) max_align = f_align;
    }
    if (self) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        if (g_managed_metadata.count(self) != 0u) {
            auto* full = reinterpret_cast<SwiftFullMetadata*>(
                static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
            full->owned_vwt.layout.size   = sizeof(void*);
            full->owned_vwt.layout.stride = sizeof(void*);
            full->owned_vwt.layout.flags  = static_cast<uint32_t>(alignof(void*) - 1u);
        }
    }
    return {nullptr, 0u};
}

SwiftMetadataResponse rt_swift_getSingletonMetadata(size_t, const void* description) {
    if (!description) {
        return {nullptr, kMetadataStateComplete};
    }
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_singleton_metadata.find(description);
    if (it != g_singleton_metadata.end()) {
        return {&it->second->kind, kMetadataStateComplete};
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindStruct,
        description,
        nullptr,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        128u);
    if (!full) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* addr_point = &full->kind;
    g_singleton_metadata[description] = full;
    g_managed_metadata.insert(addr_point);
    return {addr_point, kMetadataStateComplete};
}

const void* rt_swift_getMetatypeMetadata(const void* instance_type) {
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_metatype_metadata.find(instance_type);
    if (it != g_metatype_metadata.end()) {
        return it->second;
    }
    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, sizeof(SwiftMetatypeMetadataRecord)) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftMetatypeMetadataRecord));
    auto* rec = static_cast<SwiftMetatypeMetadataRecord*>(mem);
    init_default_vwt(rec->owned_vwt,
                     sizeof(void*),
                     sizeof(void*),
                     static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind            = kMetadataKindMetatype;
    rec->instance_type   = instance_type;
    const void* addr_point = &rec->kind;
    g_metatype_metadata[instance_type] = addr_point;
    g_managed_metadata.insert(addr_point);
    return addr_point;
}

const void* rt_swift_getObjCClassFromMetadata(const void* metadata) {
    if (!metadata || !is_valid_user_ptr(metadata)) return nullptr;
    const uintptr_t first_word = *static_cast<const uintptr_t*>(metadata);
    if (first_word == kMetadataKindObjCClassWrapper) {
        // ObjCClassWrapperMetadata: +0 kind (0x305), +8 Class
        return reinterpret_cast<const void* const*>(metadata)[1];
    }
    return metadata;
}

SwiftMetadataResponse rt_swift_getOpaqueTypeMetadata(size_t,
                                                     const void* const* arguments,
                                                     const void* descriptor,
                                                     unsigned index) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    std::string key;
    key.reserve(24u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(descriptor));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(arg0));
    append_raw_u64(key, static_cast<uint64_t>(index));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_opaque_metadata.find(key);
    if (it != g_opaque_metadata.end()) {
        return {it->second, kMetadataStateComplete};
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindOpaque,
        descriptor,
        arg0,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        64u);
    if (!full) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* addr_point = &full->kind;
    g_opaque_metadata[key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return {addr_point, kMetadataStateComplete};
}

const void* rt_swift_getOpaqueTypeConformance(const void* const* arguments,
                                              const void* descriptor,
                                              unsigned index) {
    const void* arg0 = arguments ? arguments[0] : nullptr;
    std::string key;
    key.reserve(24u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(descriptor));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(arg0));
    append_raw_u64(key, static_cast<uint64_t>(index));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_opaque_conformances.find(key);
    if (it != g_opaque_conformances.end()) {
        return it->second;
    }
    auto* rec = new SwiftWitnessTableRecord();
    rec->slots[0] = descriptor;
    rec->slots[1] = arg0;
    g_opaque_conformances[key] = rec->slots;
    return rec->slots;
}

SwiftMetadataResponse rt_swift_getAssociatedTypeWitness(size_t,
                                                        const void* wtable,
                                                        const void* conforming_type,
                                                        const void* req_base,
                                                        const void* assoc_type) {
    std::string key;
    key.reserve(32u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(wtable));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(conforming_type));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(req_base));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(assoc_type));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_assoc_type_cache.find(key);
    if (it != g_assoc_type_cache.end()) {
        return {it->second, kMetadataStateComplete};
    }
    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kMetadataKindStruct,
        assoc_type,
        conforming_type,
        sizeof(void*),
        sizeof(void*),
        static_cast<uint32_t>(alignof(void*) - 1u),
        64u);
    if (!full) {
        return {nullptr, kMetadataStateComplete};
    }
    const void* addr_point = &full->kind;
    g_assoc_type_cache[key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return {addr_point, kMetadataStateComplete};
}

const void* rt_swift_getAssociatedConformanceWitness(const void* wtable,
                                                     const void* conforming_type,
                                                     const void* assoc_type,
                                                     const void* req_base,
                                                     const void* assoc_conformance) {
    std::string key;
    key.reserve(40u);
    append_raw_u64(key, reinterpret_cast<uintptr_t>(wtable));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(conforming_type));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(assoc_type));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(req_base));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(assoc_conformance));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_assoc_conf_cache.find(key);
    if (it != g_assoc_conf_cache.end()) {
        return it->second;
    }
    auto* rec = new SwiftWitnessTableRecord();
    rec->slots[0] = assoc_conformance;
    rec->slots[1] = assoc_type;
    rec->slots[2] = conforming_type;
    g_assoc_conf_cache[key] = rec->slots;
    return rec->slots;
}

void builtin_mangled_layout(const std::string& name,
                            uintptr_t& out_kind,
                            size_t& out_size,
                            size_t& out_stride,
                            uint32_t& out_align_mask) {
    out_kind       = kMetadataKindStruct;
    out_size       = sizeof(void*);
    out_stride     = sizeof(void*);
    out_align_mask = static_cast<uint32_t>(alignof(void*) - 1u);

    if (name == "Sb" || name == "s4Int8V" || name == "s5UInt8V") {
        out_size = 1u; out_stride = 1u; out_align_mask = 0u;
    } else if (name == "s5Int16V" || name == "s6UInt16V") {
        out_size = 2u; out_stride = 2u; out_align_mask = 1u;
    } else if (name == "Sf" || name == "s5Int32V" || name == "s6UInt32V") {
        out_size = 4u; out_stride = 4u; out_align_mask = 3u;
    } else if (name == "Si" || name == "Su" || name == "Sd" ||
               name == "s5Int64V" || name == "s6UInt64V") {
        out_size = 8u; out_stride = 8u; out_align_mask = 7u;
    } else if (name == "SS") {
        out_size = 16u; out_stride = 16u; out_align_mask = 7u;
    } else if (name == "yt") {
        out_kind = kMetadataKindTuple;
        out_size = 0u; out_stride = 1u; out_align_mask = 0u;
    } else if (name == "yp") {
        out_kind = kMetadataKindExistential;
        out_size = 32u; out_stride = 32u; out_align_mask = 7u;
    } else if (name == "yXl") {
        out_kind = kMetadataKindExistential;
        out_size = 8u; out_stride = 8u; out_align_mask = 7u;
    }
}

const void* rt_swift_getTypeByMangledNameInContext(const char* type_name_start,
                                                   size_t type_name_length,
                                                   const void* context,
                                                   const void* const* generic_args) {
    if (!type_name_start || type_name_length == 0u || type_name_length > 65536u) {
        return builtin_singleton_metadata(0u);
    }
    const void* arg0 = generic_args ? generic_args[0] : nullptr;

    // Swift 6 相对封装名（__swift5_typeref 中的 symbolic reference）：
    // [0x02][int32 相对偏移 -> GOT 槽（值为类型描述符指针）][余下为标准 mangling 后缀，如 ySbG]
    if (type_name_length >= 5 && static_cast<unsigned char>(type_name_start[0]) == 0x02u) {
        int32_t rel = 0;
        memcpy(&rel, type_name_start + 1, sizeof(rel));
        const uint8_t* cell_addr = reinterpret_cast<const uint8_t*>(type_name_start) + 1 + rel;
        const void* target = nullptr;
        memcpy(&target, cell_addr, sizeof(target));
        const char* suffix = type_name_start + 5;
        const size_t suffix_len = type_name_length - 5u;

        const void* generic0 = arg0;
        if (!generic0 && suffix_len >= 3u && suffix[0] == 'y' && suffix[suffix_len - 1u] == 'G') {
            const char* arg_start = suffix + 1;
            const size_t arg_len = suffix_len - 2u;
            generic0 = rt_swift_getTypeByMangledNameInContext(
                arg_start, arg_len, context, nullptr);
        }

        uint32_t desc_flags = 0u;
        if (target) memcpy(&desc_flags, target, sizeof(desc_flags));
        uintptr_t kind = kMetadataKindStruct;
        const uint32_t desc_kind = desc_flags & 0x1Fu;
        if (desc_kind == 0x10u) kind = kMetadataKindClass;
        else if (desc_kind == 0x12u) kind = kMetadataKindEnum;
        else if (desc_kind == 0x11u) kind = kMetadataKindStruct;

        std::string cache_key("rel:");
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(target));
        append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(generic0));
        append_raw_u64(cache_key, static_cast<uint64_t>(kind));
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            auto it = g_mangled_type_cache.find(cache_key);
            if (it != g_mangled_type_cache.end()) return it->second;
        }
        SwiftFullMetadata* full = alloc_managed_full_metadata(
            kind, target, generic0, sizeof(void*), sizeof(void*),
            static_cast<uint32_t>(alignof(void*) - 1u), 0x100u);
        if (!full) return builtin_singleton_metadata(0u);

        // 解析字段类型布局：tag 0x01/0x02 为相对/间接类型描述符引用，其余为内联 mangling。
        auto field_type_layout = [&](const char* type_ptr, size_t& out_size, size_t& out_align) {
            out_size = sizeof(void*);
            out_align = alignof(void*);
            if (!type_ptr) return;
            const uint8_t* tp = reinterpret_cast<const uint8_t*>(type_ptr);
            const uint8_t tag = tp[0];
            if (tag == 0x01u || tag == 0x02u) {
                int32_t rel = 0;
                memcpy(&rel, tp + 1, sizeof(rel));
                const uint8_t* slot = tp + 1 + rel;
                const void* fdesc = nullptr;
                if (tag == 0x01u) {
                    fdesc = slot;
                } else {
                    memcpy(&fdesc, slot, sizeof(fdesc));
                }
                if (!fdesc) return;
                uint32_t fflags = 0u;
                memcpy(&fflags, fdesc, sizeof(fflags));
                const uint32_t fkind = fflags & 0x1Fu;
                const int32_t name_rel = *reinterpret_cast<const int32_t*>(
                    static_cast<const uint8_t*>(fdesc) + 8);
                const char* fname = reinterpret_cast<const char*>(
                    static_cast<const uint8_t*>(fdesc) + 8) + name_rel;
                if (fkind == 0x11u) { // struct
                    if (fname && strstr(fname, "opaque_pthread_mutex_t")) {
                        out_size = 64u; out_align = 8u;
                    } else if (fname && strstr(fname, "opaque_pthread_cond_t")) {
                        out_size = 48u; out_align = 8u;
                    } else {
                        out_size = sizeof(void*); out_align = alignof(void*);
                    }
                } else if (fkind == 0x03u) { // protocol existential
                    out_size = 40u; out_align = 8u;
                } else {
                    out_size = sizeof(void*); out_align = alignof(void*);
                }
                return;
            }
            if (strcmp(type_ptr, "Sb") == 0 || strcmp(type_ptr, "s4BoolV") == 0) {
                out_size = 1u; out_align = 1u; return;
            }
            if (strstr(type_ptr, "yyyyc") || strcmp(type_ptr, "yycSg") == 0) {
                out_size = 16u; out_align = 8u; return;
            }
            if (strcmp(type_ptr, "xSg") == 0 || strcmp(type_ptr, "SbSg") == 0) {
                // Optional<T>：T 为 Bool 时走单字节额外居民，否则按 T 大小+对齐估算
                size_t arg_size = sizeof(void*);
                if (generic0 && reinterpret_cast<uintptr_t>(generic0) >= 0x10000u) {
                    const void* const* gm = static_cast<const void* const*>(generic0);
                    const void* vwt = gm[-1];
                    if (vwt && reinterpret_cast<uintptr_t>(vwt) >= 0x10000u) {
                        const SwiftTypeLayout* lay = reinterpret_cast<const SwiftTypeLayout*>(
                            static_cast<const uint8_t*>(vwt) + 0x40u);
                        if (lay->size > 0u && lay->size <= 4096u) arg_size = lay->size;
                    }
                }
                out_size = arg_size;
                out_align = (arg_size <= 1u) ? 1u : 8u;
                return;
            }
        };

        // 按类描述符的字段偏移向量位置写入每字段偏移（Swift 对象头 16 字节起）。
        if (target) {
            const uint8_t* desc = static_cast<const uint8_t*>(target);
            uint32_t num_fields = 0u, field_off_words = 0u;
            memcpy(&num_fields, desc + 0x24, sizeof(num_fields));
            memcpy(&field_off_words, desc + 0x28, sizeof(field_off_words));
            int32_t fields_rel = 0;
            memcpy(&fields_rel, desc + 0x10, sizeof(fields_rel));
            const uint8_t* fields = desc + 0x10 + fields_rel;
            uint16_t rec_size = 0u;
            memcpy(&rec_size, fields + 10, sizeof(rec_size));
            if (rec_size >= 12u && num_fields > 0u && num_fields <= 24u &&
                field_off_words >= 10u) {
                size_t offset = sizeof(void*) * 2u;
                for (uint32_t i = 0u; i < num_fields; ++i) {
                    const uint8_t* rec = fields + 16u + static_cast<size_t>(i) * rec_size;
                    int32_t type_rel = 0;
                    memcpy(&type_rel, rec + 4, sizeof(type_rel));
                    const char* type_name = reinterpret_cast<const char*>(rec + 4) + type_rel;
                    size_t f_size = sizeof(void*), f_align = alignof(void*);
                    field_type_layout(type_name, f_size, f_align);
                    offset = (offset + f_align - 1u) & ~(f_align - 1u);
                    const size_t meta_off = static_cast<size_t>(field_off_words) * sizeof(void*) +
                                            static_cast<size_t>(i) * sizeof(void*);
                    if (meta_off >= 0x20u && meta_off + sizeof(void*) <= 0x20u + sizeof(full->abi_extra)) {
                        uint64_t val = static_cast<uint64_t>(offset);
                        memcpy(full->abi_extra + (meta_off - 0x20u), &val, sizeof(val));
                    }
                    offset += f_size;
                }
            }
        }
        const void* addr_point = &full->kind;
        {
            std::lock_guard<std::mutex> lk(g_full_meta_mu);
            g_mangled_type_cache[cache_key] = addr_point;
            g_managed_metadata.insert(addr_point);
        }
        return addr_point;
    }

    const std::string mangled(type_name_start, type_name_length);

    std::string cache_key = mangled;
    cache_key.push_back('\0');
    append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(context));
    append_raw_u64(cache_key, reinterpret_cast<uintptr_t>(arg0));

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_mangled_type_cache.find(cache_key);
    if (it != g_mangled_type_cache.end()) {
        return it->second;
    }

    uintptr_t kind       = kMetadataKindStruct;
    size_t    size       = sizeof(void*);
    size_t    stride     = sizeof(void*);
    uint32_t  align_mask = static_cast<uint32_t>(alignof(void*) - 1u);
    builtin_mangled_layout(mangled, kind, size, stride, align_mask);

    SwiftFullMetadata* full = alloc_managed_full_metadata(
        kind, context, arg0, size, stride, align_mask, 64u);
    if (!full) {
        return builtin_singleton_metadata(0u);
    }
    const void* addr_point = &full->kind;
    g_mangled_type_cache[cache_key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return addr_point;
}

const void* rt_swift_getTypeByMangledNameInContextInMetadataState(
    size_t,
    const char* type_name_start,
    size_t type_name_length,
    const void* context,
    const void* const* generic_args) {
    return rt_swift_getTypeByMangledNameInContext(
        type_name_start, type_name_length, context, generic_args);
}

const void* get_function_metadata_impl(size_t flags,
                                       size_t num_params,
                                       const void* const* params,
                                       const void* result_type) {
    std::string key;
    key.reserve((3u + num_params) * sizeof(uint64_t));
    append_raw_u64(key, static_cast<uint64_t>(flags));
    append_raw_u64(key, static_cast<uint64_t>(num_params));
    append_raw_u64(key, reinterpret_cast<uintptr_t>(result_type));
    for (size_t i = 0u; i < num_params; ++i) {
        append_raw_u64(key, reinterpret_cast<uintptr_t>(params ? params[i] : nullptr));
    }

    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    auto it = g_func_meta_cache.find(key);
    if (it != g_func_meta_cache.end()) {
        return it->second;
    }

    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, sizeof(SwiftFunctionMetadataRecord)) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftFunctionMetadataRecord));
    auto* rec = static_cast<SwiftFunctionMetadataRecord*>(mem);

    // FunctionTypeFlags 约定：convention 位于 bits 16..23（0=Swift 厚闭包 16B，1/2/3=Block/Thin/C 8B）
    const uint32_t convention = static_cast<uint32_t>((flags >> 16u) & 0xFFu);
    const size_t fn_size      = (convention == 0u) ? (2u * sizeof(void*)) : sizeof(void*);
    init_default_vwt(rec->owned_vwt,
                     fn_size,
                     fn_size,
                     static_cast<uint32_t>(alignof(void*) - 1u));
    rec->value_witnesses = &rec->owned_vwt;
    rec->kind            = kMetadataKindFunction;
    rec->flags           = flags;
    rec->result_type     = result_type;
    for (size_t i = 0u; i < num_params && i < 4u; ++i) {
        rec->params[i] = params ? params[i] : nullptr;
    }

    const void* addr_point = &rec->kind;
    g_func_meta_cache[key] = addr_point;
    g_managed_metadata.insert(addr_point);
    return addr_point;
}

const void* rt_swift_getFunctionTypeMetadata0(size_t flags, const void* result_type) {
    return get_function_metadata_impl(flags, 0u, nullptr, result_type);
}

const void* rt_swift_getFunctionTypeMetadata1(size_t flags,
                                              const void* arg0,
                                              const void* result_type) {
    const void* params[1] = {arg0};
    return get_function_metadata_impl(flags, 1u, params, result_type);
}

const void* rt_swift_getFunctionTypeMetadata2(size_t flags,
                                              const void* arg0,
                                              const void* arg1,
                                              const void* result_type) {
    const void* params[2] = {arg0, arg1};
    return get_function_metadata_impl(flags, 2u, params, result_type);
}

const void* rt_swift_getFunctionTypeMetadata3(size_t flags,
                                              const void* arg0,
                                              const void* arg1,
                                              const void* arg2,
                                              const void* result_type) {
    const void* params[3] = {arg0, arg1, arg2};
    return get_function_metadata_impl(flags, 3u, params, result_type);
}

size_t rt_swift_getTupleTypeLayout2(SwiftTypeLayout* result,
                                    const SwiftTypeLayout* elt0,
                                    const SwiftTypeLayout* elt1) {
    size_t   s0 = 0u, st0 = 0u, a0 = 1u;
    uint32_t xi0 = 0u, f0 = 0u;
    size_t   s1 = 0u, st1 = 0u, a1 = 1u;
    uint32_t xi1 = 0u, f1 = 0u;
    read_type_layout_ptr(elt0, s0, st0, a0, xi0, f0);
    read_type_layout_ptr(elt1, s1, st1, a1, xi1, f1);

    const size_t offset1    = align_up(s0, a1);
    const size_t total_size = offset1 + s1;
    const size_t max_align  = (a0 > a1) ? a0 : a1;
    const size_t stride     = (total_size == 0u) ? 0u : align_up(total_size, max_align);

    if (result) {
        result->size   = total_size;
        result->stride = stride;
        const uint32_t combined_non_align = (f0 | f1) & ~0xFFu;
        result->flags  = combined_non_align | static_cast<uint32_t>((max_align - 1u) & 0xFFu);
        result->extra_inhabitant_count = (xi0 > xi1) ? xi0 : xi1;
    }
    return offset1;
}

SwiftOffsetPair rt_swift_getTupleTypeLayout3(SwiftTypeLayout* result,
                                             const SwiftTypeLayout* elt0,
                                             const SwiftTypeLayout* elt1,
                                             const SwiftTypeLayout* elt2) {
    SwiftTypeLayout partial{};
    const size_t offset1 = rt_swift_getTupleTypeLayout2(&partial, elt0, elt1);
    const size_t offset2 = rt_swift_getTupleTypeLayout2(result, &partial, elt2);
    return {offset1, offset2};
}

// @_dynamicReplacement 钩子：返回 nullptr 表示无活跃热替换，由调用方直接执行原函数体（避免自递归）
char* rt_swift_getFunctionReplacement(char**, char*) {
    return nullptr;
}

// ============================================================================
// 第八部分：Dynamic Cast 动态类型转换
// ============================================================================

bool is_objc_class_subclass_of(const void* candidate, const void* target) {
    if (!candidate || !target) return false;
    if (candidate == target) return true;
    if (!looks_like_objc_class(candidate)) return false;

    const auto* cur = static_cast<const ObjcClass*>(candidate);
    for (int hop = 0; cur && hop < 64; ++hop) {
        if (cur == target) return true;
        if (cur->superclass == cur) break;
        cur = cur->superclass;
    }
    return false;
}

bool is_swift_or_objc_subclass(const void* sub_meta, const void* target_meta) {
    if (!sub_meta || !target_meta) return false;
    if (sub_meta == target_meta) return true;

    // 检查 Swift 类继承记录
    {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        const void* cur = sub_meta;
        for (int hop = 0; cur && hop < 64; ++hop) {
            if (cur == target_meta) return true;
            auto it = g_class_superclass.find(cur);
            if (it == g_class_superclass.end() || it->second == cur) break;
            cur = it->second;
        }
    }

    // 检查 ObjC 类继承链
    return is_objc_class_subclass_of(sub_meta, target_meta);
}

const void* rt_swift_dynamicCastClass(const void* object, const void* target_type) {
    if (!object) return nullptr;
    if (!target_type) return object;
    if (is_tagged_or_null(object)) return nullptr;

    const void* obj_meta = static_cast<const SwiftHeapObject*>(object)->metadata;
    if (is_swift_or_objc_subclass(obj_meta, target_type)) {
        return object;
    }
    return nullptr;
}

const void* rt_swift_dynamicCastClassUnconditional(const void* object,
                                                   const void* target_type,
                                                   const char* file,
                                                   unsigned line,
                                                   unsigned column) {
    if (const void* hit = rt_swift_dynamicCastClass(object, target_type)) {
        return hit;
    }
    fprintf(stderr,
            "[bir/swift] swift_dynamicCastClassUnconditional fallback at %s:%u:%u (obj=%p, target=%p)\n",
            file ? file : "<unknown>",
            line,
            column,
            object,
            target_type);
    return object;
}

const void* rt_swift_dynamicCastMetatype(const void* source_type, const void* target_type) {
    if (!source_type || !target_type) return nullptr;
    if (is_swift_or_objc_subclass(source_type, target_type)) {
        return source_type;
    }
    return nullptr;
}

const void* rt_swift_dynamicCastObjCClass(const void* object, const void* target_type) {
    if (!object) return nullptr;
    if (!target_type) return object;
    if (is_tagged_or_null(object)) return nullptr;

    const void* obj_isa = static_cast<const SwiftHeapObject*>(object)->metadata;
    if (obj_isa == target_type) return object;
    if (is_objc_class_subclass_of(obj_isa, target_type)) return object;

    // 若注册了 ObjC 目标类名，按继承链类名比对兜底
    if (looks_like_objc_class(obj_isa) && looks_like_objc_class(target_type)) {
        const auto* target_cls = static_cast<const ObjcClass*>(target_type);
        const auto* cur        = static_cast<const ObjcClass*>(obj_isa);
        for (int hop = 0; cur && hop < 64; ++hop) {
            if (cur->name == target_cls->name) return object;
            if (cur->superclass == cur) break;
            cur = cur->superclass;
        }
    }
    return nullptr;
}

const void* rt_swift_dynamicCastObjCClassUnconditional(const void* object,
                                                       const void* target_type,
                                                       const char* file,
                                                       unsigned line,
                                                       unsigned column) {
    if (const void* hit = rt_swift_dynamicCastObjCClass(object, target_type)) {
        return hit;
    }
    fprintf(stderr,
            "[bir/swift] swift_dynamicCastObjCClassUnconditional fallback at %s:%u:%u (obj=%p, target=%p)\n",
            file ? file : "<unknown>",
            line,
            column,
            object,
            target_type);
    return object;
}

const void* rt_swift_dynamicCastObjCProtocolConditional(const void* object,
                                                        size_t num_protocols,
                                                        const void* const* protocols) {
    if (!object) return nullptr;
    if (num_protocols == 0u || !protocols) return object;
    if (void* imp = bir_objc_lookup_imp(const_cast<void*>(object), "conformsToProtocol:")) {
        auto fn = reinterpret_cast<int (*)(void*, const char*, const void*)>(imp);
        for (size_t i = 0u; i < num_protocols; ++i) {
            if (protocols[i] && fn(const_cast<void*>(object), "conformsToProtocol:", protocols[i]) == 0) {
                return nullptr;
            }
        }
    }
    return object;
}

const void* rt_swift_dynamicCastObjCProtocolUnconditional(const void* object,
                                                          size_t num_protocols,
                                                          const void* const* protocols,
                                                          const char*,
                                                          unsigned,
                                                          unsigned) {
    if (const void* hit = rt_swift_dynamicCastObjCProtocolConditional(object, num_protocols, protocols)) {
        return hit;
    }
    return object;
}

void copy_or_take_value(void* dest, void* src, const void* type, bool is_take) {
    const SwiftValueWitnessTable* vwt = try_get_vwt(type);
    if (vwt) {
        if (is_take && vwt->initialize_with_take) {
            vwt->initialize_with_take(dest, src, type);
            return;
        }
        if (!is_take && vwt->initialize_with_copy) {
            vwt->initialize_with_copy(dest, src, type);
            return;
        }
        if (vwt->layout.size > 0u) {
            memcpy(dest, src, vwt->layout.size);
        }
        return;
    }
    memcpy(dest, src, sizeof(void*));
}

bool rt_swift_dynamicCast(void* dest,
                          void* src,
                          const void* src_type,
                          const void* target_type,
                          size_t flags) {
    if (!dest || !src) return false;
    const bool is_take = (flags & kCastFlagTakeOnSuccess) != 0u;

    // 1. 精确类型一致
    if (src_type == target_type) {
        copy_or_take_value(dest, src, target_type, is_take);
        return true;
    }

    const uintptr_t src_kind =
        is_valid_user_ptr(src_type) ? *static_cast<const uintptr_t*>(src_type) : kMetadataKindStruct;
    const uintptr_t dst_kind =
        is_valid_user_ptr(target_type) ? *static_cast<const uintptr_t*>(target_type) : kMetadataKindStruct;

    // 2. Opaque Existential（如 Any）拆箱
    if (src_kind == kMetadataKindExistential) {
        const void* dyn_type = reinterpret_cast<const void* const*>(src)[3];
        if (dyn_type && (dyn_type == target_type || is_swift_or_objc_subclass(dyn_type, target_type))) {
            size_t   d_sz = sizeof(void*), d_st = sizeof(void*), d_al = alignof(void*);
            uint32_t d_xi = 0u;
            read_type_layout_from_metadata(dyn_type, d_sz, d_st, d_al, d_xi);
            if (d_sz <= 3u * sizeof(void*)) {
                copy_or_take_value(dest, src, target_type, is_take);
            } else {
                auto* box = *reinterpret_cast<SwiftHeapObject**>(src);
                void* payload = box ? rt_swift_projectBox(box) : src;
                copy_or_take_value(dest, payload, target_type, is_take);
            }
            return true;
        }
    }

    // 3. 装箱进入 Any（无协议约束的 Existential）
    if (dst_kind == kMetadataKindExistential && is_valid_user_ptr(target_type)) {
        const uint32_t num_protos =
            reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(target_type) + 12u)[0];
        if (num_protos == 0u) {
            memset(dest, 0, 4u * sizeof(void*));
            size_t   s_sz = sizeof(void*), s_st = sizeof(void*), s_al = alignof(void*);
            uint32_t s_xi = 0u;
            read_type_layout_from_metadata(src_type, s_sz, s_st, s_al, s_xi);
            if (s_sz <= 3u * sizeof(void*)) {
                copy_or_take_value(dest, src, src_type, is_take);
            } else {
                SwiftBoxPair boxed = alloc_box_internal(src_type, 0u);
                if (boxed.object && boxed.buffer) {
                    copy_or_take_value(boxed.buffer, src, src_type, is_take);
                    *reinterpret_cast<SwiftHeapObject**>(dest) = boxed.object;
                }
            }
            reinterpret_cast<const void**>(dest)[3] = src_type;
            return true;
        }
    }

    // 4. 类继承层次转换（src 存放对象指针）
    if ((src_kind == kMetadataKindClass || src_kind == kMetadataKindObjCClassWrapper ||
         looks_like_objc_class(src_type)) &&
        (dst_kind == kMetadataKindClass || dst_kind == kMetadataKindObjCClassWrapper ||
         looks_like_objc_class(target_type))) {
        void* obj = *reinterpret_cast<void**>(src);
        if (obj) {
            const void* actual_target = rt_swift_getObjCClassFromMetadata(target_type);
            if (rt_swift_dynamicCastClass(obj, actual_target) ||
                rt_swift_dynamicCastObjCClass(obj, actual_target)) {
                *reinterpret_cast<void**>(dest) = obj;
                if (!is_take) {
                    rt_swift_unknownObjectRetain_n(obj, 1);
                }
                return true;
            }
        }
    }

    // 5. 失败清理
    if ((flags & kCastFlagDestroyOnFailure) != 0u) {
        if (const SwiftValueWitnessTable* vwt = try_get_vwt(src_type)) {
            if (vwt->destroy) vwt->destroy(src, src_type);
        }
    }
    if ((flags & kCastFlagUnconditional) != 0u) {
        fprintf(stderr,
                "[bir/swift] swift_dynamicCast unconditional failure (srcType=%p, targetType=%p)\n",
                src_type,
                target_type);
    }
    return false;
}

// ============================================================================
// 第九部分：单负载 / 多负载 Enum Metadata 布局与 Tag 编解码
// ============================================================================

size_t compute_single_payload_extra_tag_bytes(size_t payload_size,
                                              uint32_t empty_cases,
                                              uint32_t extra_inhabitants) {
    if (empty_cases <= extra_inhabitants) {
        return 0u;
    }
    const uint64_t remaining = static_cast<uint64_t>(empty_cases - extra_inhabitants);
    uint64_t extra_tag_values = 0u;
    if (payload_size == 0u) {
        extra_tag_values = remaining;
    } else if (payload_size >= 4u) {
        extra_tag_values = 1u;
    } else {
        const uint64_t payload_capacity = 1ull << (payload_size * 8u);
        extra_tag_values = (remaining + payload_capacity - 1u) / payload_capacity;
    }
    if (extra_tag_values == 0u) return 0u;
    if (extra_tag_values < 256u) return 1u;
    if (extra_tag_values < 65536u) return 2u;
    return 4u;
}

uint32_t read_le_uint(const uint8_t* p, size_t nbytes) {
    uint32_t v = 0u;
    const size_t n = (nbytes > 4u) ? 4u : nbytes;
    for (size_t i = 0u; i < n; ++i) {
        v |= static_cast<uint32_t>(p[i]) << (i * 8u);
    }
    return v;
}

void write_le_uint(uint8_t* p, size_t nbytes, uint32_t v) {
    const size_t n = (nbytes > 4u) ? 4u : nbytes;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

void rt_swift_initEnumMetadataSinglePayload(void* self,
                                            size_t,
                                            const void* payload_layout,
                                            unsigned empty_cases) {
    size_t   p_size   = 0u;
    size_t   p_stride = 0u;
    size_t   p_align  = 1u;
    uint32_t p_xi     = 0u;
    uint32_t p_flags  = 0u;
    if (payload_layout) {
        read_type_layout_ptr(payload_layout, p_size, p_stride, p_align, p_xi, p_flags);
    }

    const size_t extra_bytes =
        compute_single_payload_extra_tag_bytes(p_size, empty_cases, p_xi);
    const size_t total_size   = p_size + extra_bytes;
    const size_t total_stride =
        (total_size == 0u) ? 1u : align_up(total_size, p_align);

    if (!self) return;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_enum_layouts[self] = SwiftEnumLayoutInfo{
        p_size, extra_bytes, p_xi, empty_cases, 1u, total_size, total_stride, p_align};

    if (g_managed_metadata.count(self) != 0u) {
        auto* full = reinterpret_cast<SwiftFullMetadata*>(
            static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
        full->kind                    = kMetadataKindEnum;
        full->owned_vwt.layout.size   = total_size;
        full->owned_vwt.layout.stride = total_stride;
        full->owned_vwt.layout.flags  = static_cast<uint32_t>((p_align - 1u) & 0xFFu);
    }
}

void rt_swift_initEnumMetadataMultiPayload(void* self,
                                           size_t,
                                           unsigned num_payloads,
                                           const void* const* payload_types) {
    size_t max_payload_size = 0u;
    size_t max_align        = 1u;
    for (unsigned i = 0u; i < num_payloads; ++i) {
        size_t   p_size = 0u, p_stride = 0u, p_align = 1u;
        uint32_t p_xi = 0u, p_flags = 0u;
        read_type_layout_ptr(
            payload_types ? payload_types[i] : nullptr, p_size, p_stride, p_align, p_xi, p_flags);
        if (p_size > max_payload_size) max_payload_size = p_size;
        if (p_align > max_align) max_align = p_align;
    }

    size_t extra_bytes = 1u;
    if (num_payloads >= 65535u) {
        extra_bytes = 4u;
    } else if (num_payloads >= 255u) {
        extra_bytes = 2u;
    }

    const size_t total_size   = max_payload_size + extra_bytes;
    const size_t total_stride = (total_size == 0u) ? 1u : align_up(total_size, max_align);

    if (!self) return;
    std::lock_guard<std::mutex> lk(g_full_meta_mu);
    g_enum_layouts[self] = SwiftEnumLayoutInfo{
        max_payload_size, extra_bytes, 0u, 0u, num_payloads, total_size, total_stride, max_align};

    if (g_managed_metadata.count(self) != 0u) {
        auto* full = reinterpret_cast<SwiftFullMetadata*>(
            static_cast<uint8_t*>(self) - offsetof(SwiftFullMetadata, kind));
        full->kind                    = kMetadataKindEnum;
        full->owned_vwt.layout.size   = total_size;
        full->owned_vwt.layout.stride = total_stride;
        full->owned_vwt.layout.flags  = static_cast<uint32_t>((max_align - 1u) & 0xFFu);
    }
}

using GetExtraInhabitantTagFn =
    unsigned (*)(const void* value, unsigned num_extra_inhabitants, const void* payload_type);
using StoreExtraInhabitantTagFn =
    void (*)(void* value, unsigned which_case, unsigned num_extra_inhabitants, const void* payload_type);

unsigned rt_swift_getEnumTagSinglePayloadGeneric(const void* value,
                                                 unsigned empty_cases,
                                                 const void* payload_type,
                                                 GetExtraInhabitantTagFn get_xi_tag) {
    if (!value) return 0u;
    size_t   payload_size = sizeof(void*), payload_stride = sizeof(void*), payload_align = alignof(void*);
    uint32_t payload_xi   = 0u;
    read_type_layout_from_metadata(payload_type, payload_size, payload_stride, payload_align, payload_xi);

    const size_t extra_bytes =
        compute_single_payload_extra_tag_bytes(payload_size, empty_cases, payload_xi);
    const auto* raw = static_cast<const uint8_t*>(value);

    if (extra_bytes > 0u) {
        const uint32_t extra_tag = read_le_uint(raw + payload_size, extra_bytes);
        if (extra_tag != 0u) {
            uint32_t case_idx = 0u;
            if (payload_size == 0u) {
                case_idx = extra_tag - 1u;
            } else if (payload_size >= 4u) {
                case_idx = read_le_uint(raw, 4u);
            } else {
                const uint32_t payload_idx = read_le_uint(raw, payload_size);
                case_idx = ((extra_tag - 1u) << (payload_size * 8u)) | payload_idx;
            }
            return payload_xi + 1u + case_idx;
        }
    }

    if (payload_xi > 0u && get_xi_tag) {
        return get_xi_tag(value, payload_xi, payload_type);
    }
    return 0u;
}

void rt_swift_storeEnumTagSinglePayloadGeneric(void* value,
                                               unsigned which_case,
                                               unsigned empty_cases,
                                               const void* payload_type,
                                               StoreExtraInhabitantTagFn store_xi_tag) {
    if (!value) return;
    size_t   payload_size = sizeof(void*), payload_stride = sizeof(void*), payload_align = alignof(void*);
    uint32_t payload_xi   = 0u;
    read_type_layout_from_metadata(payload_type, payload_size, payload_stride, payload_align, payload_xi);

    const size_t extra_bytes =
        compute_single_payload_extra_tag_bytes(payload_size, empty_cases, payload_xi);
    auto* raw = static_cast<uint8_t*>(value);

    if (which_case == 0u) {
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, 0u);
        }
        return;
    }

    if (which_case <= payload_xi) {
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, 0u);
        }
        if (store_xi_tag) {
            store_xi_tag(value, which_case, payload_xi, payload_type);
        }
        return;
    }

    const uint32_t idx = which_case - payload_xi - 1u;
    if (payload_size > 0u) {
        memset(raw, 0, payload_size);
    }

    if (payload_size == 0u) {
        if (extra_bytes > 0u) {
            write_le_uint(raw, extra_bytes, idx + 1u);
        }
    } else if (payload_size >= 4u) {
        write_le_uint(raw, 4u, idx);
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, 1u);
        }
    } else {
        const unsigned bits        = static_cast<unsigned>(payload_size * 8u);
        const uint32_t payload_idx = idx & ((1u << bits) - 1u);
        const uint32_t extra_tag   = (idx >> bits) + 1u;
        write_le_uint(raw, payload_size, payload_idx);
        if (extra_bytes > 0u) {
            write_le_uint(raw + payload_size, extra_bytes, extra_tag);
        }
    }
}

unsigned rt_swift_getEnumCaseMultiPayload(const void* value, const void* enum_type) {
    if (!value) return 0u;
    const auto* raw = static_cast<const uint8_t*>(value);

    SwiftEnumLayoutInfo info{};
    bool found = false;
    if (enum_type) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        auto it = g_enum_layouts.find(enum_type);
        if (it != g_enum_layouts.end()) {
            info  = it->second;
            found = true;
        }
    }

    if (found && info.extra_tag_bytes > 0u) {
        const uint32_t tag = read_le_uint(raw + info.payload_size, info.extra_tag_bytes);
        if (tag < info.payload_cases || info.payload_size == 0u) {
            return tag;
        }
        const uint32_t empty_idx = read_le_uint(raw, info.payload_size);
        return info.payload_cases + empty_idx;
    }

    if (const SwiftValueWitnessTable* vwt = try_get_vwt(enum_type)) {
        if (vwt->layout.size > 0u) {
            return static_cast<unsigned>(raw[vwt->layout.size - 1u]);
        }
    }
    return 0u;
}

void rt_swift_storeEnumTagMultiPayload(void* value, const void* enum_type, unsigned which_case) {
    if (!value) return;
    auto* raw = static_cast<uint8_t*>(value);

    SwiftEnumLayoutInfo info{};
    bool found = false;
    if (enum_type) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        auto it = g_enum_layouts.find(enum_type);
        if (it != g_enum_layouts.end()) {
            info  = it->second;
            found = true;
        }
    }

    if (found && info.extra_tag_bytes > 0u) {
        if (which_case < info.payload_cases || info.payload_size == 0u) {
            write_le_uint(raw + info.payload_size, info.extra_tag_bytes, which_case);
            return;
        }
        const uint32_t empty_idx = which_case - info.payload_cases;
        memset(raw, 0, info.payload_size);
        write_le_uint(raw, info.payload_size, empty_idx);
        write_le_uint(raw + info.payload_size, info.extra_tag_bytes, info.payload_cases);
        return;
    }

    if (const SwiftValueWitnessTable* vwt = try_get_vwt(enum_type)) {
        if (vwt->layout.size > 0u) {
            raw[vwt->layout.size - 1u] = static_cast<uint8_t>(which_case & 0xFFu);
        }
    }
}

// ============================================================================
// 第十部分：KeyPath 实现
// ============================================================================

void* rt_swift_getKeyPath(const void* pattern, const void* arguments) {
    if (!arguments && pattern) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        auto it = g_keypath_cache.find(pattern);
        if (it != g_keypath_cache.end()) {
            retain_heap_object_n(&it->second->header, 1);
            return it->second;
        }
    }

    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, sizeof(SwiftKeyPathObject)) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, sizeof(SwiftKeyPathObject));
    auto* kp = static_cast<SwiftKeyPathObject*>(mem);
    kp->header.metadata = builtin_singleton_metadata(3u);
    kp->header.refcount.store(1, std::memory_order_relaxed);
    kp->magic       = kSwiftKeyPathMagic;
    kp->pattern     = pattern;
    kp->arguments   = arguments;
    kp->byte_offset = 0u;
    kp->has_offset  = 0u;

    // 解析标准 Swift KeyPath 模版中的首组件存储属性偏移（struct=1 / class=3）
    if (is_valid_user_ptr(pattern)) {
        const auto* words = static_cast<const uint32_t*>(pattern);
        // words[0..2] = kvc/root/leaf 相对偏移，words[3] = buffer header，words[4] = 第一组件头
        const uint32_t buf_hdr  = words[3];
        const uint32_t buf_size = buf_hdr & 0x00FFFFFFu;
        if (buf_size >= 4u && buf_size <= 4096u) {
            const uint32_t comp_hdr  = words[4];
            const uint32_t comp_kind = (comp_hdr >> 24u) & 0x7Fu;
            const uint32_t payload   = comp_hdr & 0x00FFFFFFu;
            if (comp_kind == 1u || comp_kind == 3u) {
                if (payload < 0x00FFFFFEu) {
                    kp->byte_offset = payload;
                    kp->has_offset  = 1u;
                } else if (payload == 0x00FFFFFFu && buf_size >= 8u) {
                    kp->byte_offset = words[5];
                    kp->has_offset  = 1u;
                }
            }
        }
    }

    if (!arguments && pattern) {
        std::lock_guard<std::mutex> lk(g_full_meta_mu);
        g_keypath_cache[pattern] = kp;
        // 缓存持有一份额外引用，调用方持有一份返回引用
        kp->header.refcount.fetch_add(1, std::memory_order_relaxed);
    }
    return kp;
}

void rt_swift_getAtKeyPath(void* result, const void* root, const void* key_path) {
    if (!result || !root) return;
    size_t offset = 0u;
    if (is_valid_user_ptr(key_path)) {
        const auto* kp = static_cast<const SwiftKeyPathObject*>(key_path);
        if (kp->magic == kSwiftKeyPathMagic && kp->has_offset != 0u) {
            offset = kp->byte_offset;
        }
    }
    memcpy(result, static_cast<const uint8_t*>(root) + offset, sizeof(void*));
}

// ============================================================================
// 第十一部分：Concurrency（Continuation / Coroutine / Task 切换与取消）
// ============================================================================

void* rt_swift_continuation_init(void* context, size_t flags) {
    void* current_task = nullptr;
    if (void* fn = bir_resolve_swift_ext_symbol("swift_getCurrentAsyncTask")) {
        current_task = reinterpret_cast<void* (*)()>(fn)();
    }
    void* handle = current_task ? current_task : context;
    if (!handle) {
        handle = &g_swift_force_load_anchor;
    }

    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    SwiftContinuationState state{};
    state.context   = context;
    state.flags     = flags;
    state.resumed   = false;
    state.has_error = false;
    state.error_obj = nullptr;
    g_continuations[handle] = state;
    if (context && context != handle) {
        g_continuations[context] = state;
    }
    return handle;
}

void rt_swift_continuation_await(void* context) {
    if (!context) return;
    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    auto it = g_continuations.find(context);
    if (it != g_continuations.end() && it->second.resumed) {
        g_continuations.erase(it);
    }
}

void rt_swift_continuation_resume(void* task) {
    if (!task) return;
    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    auto& st = g_continuations[task];
    st.resumed   = true;
    st.has_error = false;
    st.error_obj = nullptr;
    if (st.context && st.context != task) {
        auto& ctx_st = g_continuations[st.context];
        ctx_st.resumed   = true;
        ctx_st.has_error = false;
        ctx_st.error_obj = nullptr;
    }
}

void rt_swift_continuation_throwingResume(void* task) {
    rt_swift_continuation_resume(task);
}

void rt_swift_continuation_throwingResumeWithError(void* task, void* error) {
    if (!task) return;
    std::lock_guard<std::mutex> lk(g_concurrency_mu);
    auto& st = g_continuations[task];
    st.resumed   = true;
    st.has_error = true;
    st.error_obj = error;
    if (st.context && st.context != task) {
        auto& ctx_st = g_continuations[st.context];
        ctx_st.resumed   = true;
        ctx_st.has_error = true;
        ctx_st.error_obj = error;
    }
}

void* rt_swift_coroFrameAlloc(size_t size, uint64_t) {
    if (size > kSwiftMaxAllocBytes) return nullptr;
    const size_t alloc_size = (size == 0u) ? kSwiftDefaultAlign : align_up(size, kSwiftDefaultAlign);
    void* mem = nullptr;
    if (posix_memalign(&mem, kSwiftDefaultAlign, alloc_size) != 0 || !mem) {
        return nullptr;
    }
    memset(mem, 0, alloc_size);
    return mem;
}

void rt_swift_coroFrameDealloc(void* frame) {
    if (frame) free(frame);
}

void rt_swift_task_switch(void*, void*, void* new_executor_identity, void*) {
    g_tls_executor_id = new_executor_identity;
}

void* rt_swift_task_addCancellationHandler(void (*handler)(void*), void* context) {
    auto* node = new SwiftCancellationHandlerNode();
    node->handler = handler;
    node->context = context;
    node->next    = g_tls_cancel_head;
    g_tls_cancel_head = node;
    {
        std::lock_guard<std::mutex> lk(g_concurrency_mu);
        g_live_cancel_handlers.insert(node);
    }
    return node;
}

void rt_swift_task_removeCancellationHandler(void* record) {
    if (!record) return;
    auto* target = static_cast<SwiftCancellationHandlerNode*>(record);
    {
        std::lock_guard<std::mutex> lk(g_concurrency_mu);
        if (g_live_cancel_handlers.erase(target) == 0u) {
            return;
        }
    }
    SwiftCancellationHandlerNode** cur = &g_tls_cancel_head;
    while (*cur) {
        if (*cur == target) {
            *cur = target->next;
            break;
        }
        cur = &((*cur)->next);
    }
    delete target;
}

// ============================================================================
// 第十二部分：唯一引用判定、逃逸闭包检查与密码学随机源
// ============================================================================

bool rt_swift_isUniquelyReferencedNonObjC_nonNull(const void* object) {
    if (!object || is_tagged_or_null(object) || is_static_singleton(object)) {
        return false;
    }
    if (looks_like_objc_instance(object)) {
        return false;
    }
    const auto* heap_obj = static_cast<const SwiftHeapObject*>(object);
    return heap_obj->refcount.load(std::memory_order_acquire) == 1;
}

bool rt_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject(uintptr_t bits) {
    if (bits == 0u) return false;
    if ((bits & (kBridgeObjBitImmortal | kBridgeObjBitCocoa | kBridgeObjBitSmall)) != 0u) {
        return false;
    }
    if ((bits & 0x7u) != 0u) return false;
    const void* ptr = reinterpret_cast<const void*>(bits);
    return rt_swift_isUniquelyReferencedNonObjC_nonNull(ptr);
}

bool rt_swift_isEscapingClosureAtFileLocation(const void* object,
                                              const char* filename,
                                              int32_t filename_length,
                                              int32_t line,
                                              int32_t column,
                                              unsigned) {
    if (!object || is_tagged_or_null(object)) {
        return false;
    }
    const bool unique = rt_swift_isUniquelyReferencedNonObjC_nonNull(object);
    if (!unique) {
        if (filename && filename_length > 0 && filename_length < 4096) {
            fprintf(stderr,
                    "[bir/swift] escaping closure check triggered at %.*s:%d:%d\n",
                    filename_length,
                    filename,
                    line,
                    column);
        }
        return true;
    }
    return false;
}

void rt_swift_stdlib_random(void* buf, intptr_t nbytes) {
    if (!buf || nbytes <= 0) return;
    const size_t total = static_cast<size_t>(nbytes);
#if defined(__APPLE__) || defined(__ANDROID__)
    arc4random_buf(buf, total);
#else
    auto* out = static_cast<uint8_t*>(buf);
    size_t filled = 0u;
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        while (filled < total) {
            const ssize_t r = read(fd, out + filled, total - filled);
            if (r <= 0) break;
            filled += static_cast<size_t>(r);
        }
        close(fd);
    }
    if (filled < total) {
        static std::atomic<uint64_t> s_fallback_seed{0x9E3779B97F4A7C15ull};
        uint64_t x = s_fallback_seed.fetch_add(0xBF58476D1CE4E5B9ull, std::memory_order_relaxed) ^
                     reinterpret_cast<uintptr_t>(buf);
        while (filled < total) {
            x ^= x >> 12u;
            x ^= x << 25u;
            x ^= x >> 27u;
            const uint64_t r = x * 0x2545F4914F6CDD1Dull;
            const size_t chunk = (total - filled < sizeof(r)) ? (total - filled) : sizeof(r);
            memcpy(out + filled, &r, chunk);
            filled += chunk;
        }
    }
#endif
}

} // namespace
} // namespace bir

// ============================================================================
// 统一符号解析入口（支持可选前导 '_' / '__'）
// ============================================================================

extern "C" void* bir_swift_empty_array_storage() {
    return bir::empty_array_storage_addr();
}

extern "C" void* bir_swift_empty_dictionary_storage() {
    return bir::empty_dictionary_storage_addr();
}

extern "C" void* bir_resolve_swift_full_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    const char* no_leading = s;
    while (*no_leading == '_') ++no_leading;

    // 1. 单例存储与 _swift_FORCE_LOAD_$_* 链接锚点
    if (strcmp(no_leading, "swiftEmptyArrayStorage") == 0) {
        bir::ensure_empty_singletons_initialized();
        return &bir::g_empty_array_storage;
    }
    if (strcmp(no_leading, "swiftEmptyDictionarySingleton") == 0) {
        bir::ensure_empty_singletons_initialized();
        return &bir::g_empty_dictionary_singleton;
    }
    if (strcmp(no_leading, "swiftEmptySetSingleton") == 0) {
        bir::ensure_empty_singletons_initialized();
        return &bir::g_empty_set_singleton;
    }
    if (strncmp(no_leading, "swift_FORCE_LOAD_$_", 19u) == 0) {
        return &bir::g_swift_force_load_anchor;
    }

    // 2. Heap / Box / Error / Array Value Witness 操作
    if (strcmp(s, "swift_allocBox") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocBox);
    if (strcmp(s, "swift_projectBox") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_projectBox);
    if (strcmp(s, "swift_deallocBox") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deallocBox);
    if (strcmp(s, "swift_makeBoxUnique") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_makeBoxUnique);
    if (strcmp(s, "swift_allocError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocError);
    if (strcmp(s, "swift_getErrorValue") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getErrorValue);
    if (strcmp(s, "swift_willThrowTypedImpl") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_willThrowTypedImpl);
    if (strcmp(s, "swift_unexpectedError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unexpectedError);
    if (strcmp(s, "swift_errorInMain") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_errorInMain);
    if (strcmp(s, "swift_deletedMethodError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deletedMethodError);
    if (strcmp(s, "swift_initStackObject") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initStackObject);
    if (strcmp(s, "swift_initStaticObject") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initStaticObject);
    if (strcmp(s, "swift_setDeallocating") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_setDeallocating);
    if (strcmp(s, "swift_deallocPartialClassInstance") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_deallocPartialClassInstance);
    if (strcmp(s, "swift_arrayDestroy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayDestroy);
    if (strcmp(s, "swift_arrayInitWithCopy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayInitWithCopy);
    if (strcmp(s, "swift_arrayInitWithTakeFrontToBack") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayInitWithTakeFrontToBack);
    if (strcmp(s, "swift_arrayInitWithTakeBackToFront") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_arrayInitWithTakeBackToFront);

    // 3. ARC 计数缩放 / Unowned / Weak / UnknownObject 引用操作
    if (strcmp(s, "swift_bridgeObjectRetain_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_bridgeObjectRetain_n);
    if (strcmp(s, "swift_bridgeObjectRelease_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_bridgeObjectRelease_n);
    if (strcmp(s, "swift_unknownObjectRetain_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectRetain_n);
    if (strcmp(s, "swift_unknownObjectRelease_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectRelease_n);
    if (strcmp(s, "swift_unownedRetain") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetain);
    if (strcmp(s, "swift_unownedRetain_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetain_n);
    if (strcmp(s, "swift_unownedRelease") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRelease);
    if (strcmp(s, "swift_unownedRelease_n") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRelease_n);
    if (strcmp(s, "swift_unownedRetainStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetainStrong);
    if (strcmp(s, "swift_unownedRetainStrongAndRelease") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unownedRetainStrongAndRelease);
    if (strcmp(s, "swift_weakAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakAssign);
    if (strcmp(s, "swift_weakCopyInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakCopyInit);
    if (strcmp(s, "swift_weakCopyAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakCopyAssign);
    if (strcmp(s, "swift_weakTakeInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakTakeInit);
    if (strcmp(s, "swift_weakTakeAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_weakTakeAssign);
    if (strcmp(s, "swift_unknownObjectUnownedInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedInit);
    if (strcmp(s, "swift_unknownObjectUnownedDestroy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedDestroy);
    if (strcmp(s, "swift_unknownObjectUnownedAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedAssign);
    if (strcmp(s, "swift_unknownObjectUnownedLoadStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedLoadStrong);
    if (strcmp(s, "swift_unknownObjectUnownedCopyInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedCopyInit);
    if (strcmp(s, "swift_unknownObjectUnownedCopyAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedCopyAssign);
    if (strcmp(s, "swift_unknownObjectUnownedTakeInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedTakeInit);
    if (strcmp(s, "swift_unknownObjectUnownedTakeAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectUnownedTakeAssign);
    if (strcmp(s, "swift_unknownObjectWeakInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakInit);
    if (strcmp(s, "swift_unknownObjectWeakDestroy") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakDestroy);
    if (strcmp(s, "swift_unknownObjectWeakAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakAssign);
    if (strcmp(s, "swift_unknownObjectWeakLoadStrong") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakLoadStrong);
    if (strcmp(s, "swift_unknownObjectWeakCopyInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakCopyInit);
    if (strcmp(s, "swift_unknownObjectWeakCopyAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakCopyAssign);
    if (strcmp(s, "swift_unknownObjectWeakTakeInit") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakTakeInit);
    if (strcmp(s, "swift_unknownObjectWeakTakeAssign") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_unknownObjectWeakTakeAssign);

    // 4. Metadata 分配与查询
    if (strcmp(s, "swift_allocateGenericClassMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocateGenericClassMetadata);
    if (strcmp(s, "swift_allocateGenericValueMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_allocateGenericValueMetadata);
    if (strcmp(s, "swift_updateClassMetadata2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_updateClassMetadata2);
    if (strcmp(s, "swift_getSingletonMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getSingletonMetadata);
    if (strcmp(s, "swift_getMetatypeMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getMetatypeMetadata);
    if (strcmp(s, "swift_getObjCClassFromMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getObjCClassFromMetadata);
    if (strcmp(s, "swift_getOpaqueTypeMetadata") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getOpaqueTypeMetadata);
    if (strcmp(s, "swift_getOpaqueTypeConformance") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getOpaqueTypeConformance);
    if (strcmp(s, "swift_getAssociatedTypeWitness") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getAssociatedTypeWitness);
    if (strcmp(s, "swift_getAssociatedConformanceWitness") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getAssociatedConformanceWitness);
    if (strcmp(s, "swift_getTypeByMangledNameInContext") == 0 ||
        strcmp(s, "swift_getTypeByMangledNameInContext2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTypeByMangledNameInContext);
    if (strcmp(s, "swift_getTypeByMangledNameInContextInMetadataState") == 0 ||
        strcmp(s, "swift_getTypeByMangledNameInContextInMetadataState2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTypeByMangledNameInContextInMetadataState);
    if (strcmp(s, "swift_getFunctionTypeMetadata0") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata0);
    if (strcmp(s, "swift_getFunctionTypeMetadata1") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata1);
    if (strcmp(s, "swift_getFunctionTypeMetadata2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata2);
    if (strcmp(s, "swift_getFunctionTypeMetadata3") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionTypeMetadata3);
    if (strcmp(s, "swift_getTupleTypeLayout2") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeLayout2);
    if (strcmp(s, "swift_getTupleTypeLayout3") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getTupleTypeLayout3);
    if (strcmp(s, "swift_getFunctionReplacement") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getFunctionReplacement);

    // 5. Dynamic Cast 动态类型转换
    if (strcmp(s, "swift_dynamicCast") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCast);
    if (strcmp(s, "swift_dynamicCastClass") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastClass);
    if (strcmp(s, "swift_dynamicCastClassUnconditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastClassUnconditional);
    if (strcmp(s, "swift_dynamicCastMetatype") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastMetatype);
    if (strcmp(s, "swift_dynamicCastObjCClass") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCClass);
    if (strcmp(s, "swift_dynamicCastObjCClassUnconditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCClassUnconditional);
    if (strcmp(s, "swift_dynamicCastObjCProtocolConditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCProtocolConditional);
    if (strcmp(s, "swift_dynamicCastObjCProtocolUnconditional") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_dynamicCastObjCProtocolUnconditional);

    // 6. Enum 布局与标签编解码
    if (strcmp(s, "swift_initEnumMetadataSinglePayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initEnumMetadataSinglePayload);
    if (strcmp(s, "swift_initEnumMetadataMultiPayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_initEnumMetadataMultiPayload);
    if (strcmp(s, "swift_getEnumTagSinglePayloadGeneric") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getEnumTagSinglePayloadGeneric);
    if (strcmp(s, "swift_storeEnumTagSinglePayloadGeneric") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_storeEnumTagSinglePayloadGeneric);
    if (strcmp(s, "swift_getEnumCaseMultiPayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getEnumCaseMultiPayload);
    if (strcmp(s, "swift_storeEnumTagMultiPayload") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_storeEnumTagMultiPayload);

    // 7. KeyPath
    if (strcmp(s, "swift_getKeyPath") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getKeyPath);
    if (strcmp(s, "swift_getAtKeyPath") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_getAtKeyPath);

    // 8. Concurrency / Continuation / Coroutine / Cancellation
    if (strcmp(s, "swift_continuation_init") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_init);
    if (strcmp(s, "swift_continuation_await") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_await);
    if (strcmp(s, "swift_continuation_resume") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_resume);
    if (strcmp(s, "swift_continuation_throwingResume") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_throwingResume);
    if (strcmp(s, "swift_continuation_throwingResumeWithError") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_continuation_throwingResumeWithError);
    if (strcmp(s, "swift_coroFrameAlloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_coroFrameAlloc);
    if (strcmp(s, "swift_coroFrameDealloc") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_coroFrameDealloc);
    if (strcmp(s, "swift_task_switch") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_switch);
    if (strcmp(s, "swift_task_addCancellationHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_addCancellationHandler);
    if (strcmp(s, "swift_task_removeCancellationHandler") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_task_removeCancellationHandler);
    if (strcmp(s, "swift_async_extendedFramePointerFlags") == 0)
        return &bir::g_swift_async_extended_fp_flags;

    // 9. 唯一引用、逃逸检查与随机数
    if (strcmp(s, "swift_isUniquelyReferencedNonObjC_nonNull") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_isUniquelyReferencedNonObjC_nonNull);
    if (strcmp(s, "swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject") == 0 ||
        strcmp(s, "swift_isUniquelyReferenced_nonNull_bridgeObject") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_isUniquelyReferencedNonObjC_nonNull_bridgeObject);
    if (strcmp(s, "swift_isEscapingClosureAtFileLocation") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_isEscapingClosureAtFileLocation);
    if (strcmp(s, "swift_stdlib_random") == 0)
        return reinterpret_cast<void*>(bir::rt_swift_stdlib_random);

    return nullptr;
}
